
#include "mainwindow.h"
#include "./ui_mainwindow.h"
#include "ThreadedCapture.h"
#include "ThreadedPlayerStatus.h"
#include "FastLatencyWindow.h"
#include "ThreadAffinity.h"
#include "HereSphereSync.h"
#include <gdiplus.h>
#include <sys/timeb.h>
#include <eh.h> // required for _set_se_translator
#include <stdexcept>
#include <stacktrace> // Requires C++23
#include <deque>
#include <memory_resource>
#include <algorithm>
#include <ranges>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <vector>
#include <QFile>
#include <QTextStream>
#include <QDateTime>
#include <QDir>
#include <limits>
#include <windows.h>    //  Win32 API: CreateMutexW / MessageBoxW / GetLastError / CloseHandle
#include <functional>
#include <cmath>
#include <QStringView>

#include <winrt/base.h> // WinRT apartment init (must happen before QApplication)

using namespace Gdiplus; // Required for Graphics in WndProc
#pragma comment (lib,"Gdiplus.lib")

#pragma comment(lib, "winmm.lib") // Required for timeBeginPeriod

//---------------------------------------------------------------
// Global Qt message handler — asynchronous producer-consumer design:
//  - producer (any thread, incl. the UI): formats the line and pushes it
//    into a bounded in-memory queue. No disk I/O on the caller path, so a
//    stuck hard drive can never freeze the UI / tracking loop.
//  - consumer (dedicated low-priority std::thread): drains the queue in
//    order and writes to <exe directory>\execution.log plus stderr.
// Installed at the very top of main(), BEFORE QApplication, so
// WinRtBleManager / Buttplug / OpenCV diagnostics are all captured.
//---------------------------------------------------------------
static QFile        g_logFile;
static QTextStream* g_logStream = nullptr;
static std::mutex    g_logMutex; // Protects g_logFile/g_logStream (consumer writes vs. main-thread open)

//--- Async log queue (producer -> consumer) ------------------------------
static std::mutex              g_logQueueMutex;
static std::condition_variable g_logQueueCvar;
static std::deque<QString>     g_logQueue;
static std::atomic<bool>       g_logQueueStop{ false };
static std::thread             g_logWorkerThread;
static size_t                  g_logDroppedCount = 0;
static const size_t            g_logQueueMax = 4096; // Back-pressure cap: oldest lines are dropped

std::atomic<int> g_max_device_pos{ 50 };
int g_max_segments = 4;
int g_max_segments_between_plateaus = 2;

double g_max_originspeed_diff = 1.25;
double g_max_planned_time_deviation = 30.0;
double g_max_planned_time_deviation_with_hold_zones = 50.0;
int g_max_result_time_deviation = 100;

double g_add_available_time_on_max_speed_forward_ms = 30.0;
double g_add_available_time_on_max_speed_backward_ms = 0.0;

int g_min_plateau_planned_ms = 300;
int g_min_plateau_result_ms = 200;
int g_min_move_duration_near_plateau_planned_ms = 250;
int g_min_move_duration_near_plateau_result_ms = 200;

int g_min_stroke_duration_planned_ms = 100;
int g_min_stroke_duration_result_ms = 80;
int g_min_time_reserve_for_set_single_slot = 80;
int g_min_stroke_wait_from_start_ms = 100;

int g_min_segment_duration_forward_ms = 80;
int g_min_segment_duration_backward_ms = 100;

int g_max_stroke_delay_until_the_end_ms = 0;
int g_min_time_offset_from_expected_time_to_action_start_ms_for_dir_check = 100;

int g_max_hold_zone_epsilon = 3;
int g_fredorch_start_delay = 50;
int g_fredorch_get_video_play_run_status_delay = 100; // for get video play run status == true
int g_delta_move_end_wait = 50;
double g_max_pos_diff_on_single_move_mm = 20.0;
int g_max_finished_stroke_end_video_time_dif_ms = 200;
int dt_final_stroke_wait = 120;
int g_max_peak_diff_err = 200;

double g_direction_noise_threshold = 2.5;
__int64 g_direction_max_look_back_ms = 400;

double g_find_turnaround_peak_noise_threshold = 1.0;
int g_find_turnaround_expected_peak_time_max_look_back_ms = 400;

double g_stalled_noise_threshold = 2.0;
int g_stalled_max_dtime_ms = 4000;
int g_stalled_min_dtime_ms = 1000;

//-----------------------------------------

double g_zero_pos_mm = 0.0;
fredorch_slots_info g_fredorch_slots_info;
fredorch_data g_fd;

// Producer side: called from the Qt message handler (any thread).
// Fast and non-blocking: enqueue only, no disk I/O.
static void log_enqueue(const QString& line)
{
    {
        std::lock_guard<std::mutex> lock(g_logQueueMutex);
        if (g_logQueue.size() >= g_logQueueMax)
        {
            // Disk stuck (or consumer too slow): drop oldest lines so memory
            // stays bounded and the caller is never blocked.
            g_logQueue.pop_front();
            if ((++g_logDroppedCount & 0x3FF) == 1) // report first drop, then every 1024th
            {
                // Bypass the queue (direct fprintf) so the producer never re-enters.
                fprintf(stderr, "(async log) queue full: dropping oldest lines, total dropped so far: %zu\n",
                        g_logDroppedCount);
            }
        }
        g_logQueue.push_back(line);
    }
    g_logQueueCvar.notify_one();
}

// Consumer side: dedicated worker thread performing all file I/O.
static void log_worker_loop()
{
    // Low priority: a flush hanging on a stuck disk should steal as little
    // CPU time from the realtime tracking / UI threads as possible.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    std::vector<QString> batch;
    while (true)
    {
        bool stop;
        {
            std::unique_lock<std::mutex> lock(g_logQueueMutex);
            g_logQueueCvar.wait(lock, [] {
                return !g_logQueue.empty() || g_logQueueStop.load(std::memory_order_relaxed);
            });
            stop = g_logQueueStop.load(std::memory_order_relaxed);
            batch.clear();
            while (!g_logQueue.empty())
            {
                batch.push_back(std::move(g_logQueue.front()));
                g_logQueue.pop_front();
            }
        }
        if (stop && batch.empty())
            break; // All queued lines have been flushed; worker can exit.

        // --- File I/O outside the queue lock: a stuck disk never blocks producers ---
        {
            std::lock_guard<std::mutex> lock(g_logMutex);
            if (g_logStream)
            {
                for (const QString& line : batch)
                    *g_logStream << line;
                g_logStream->flush(); // one flush per batch (not per line) — fewer disk I/O
            }
        }
        // Mirror the batch to stderr (useful when running from a console).
        for (const QString& line : batch)
            fprintf(stderr, "%s", line.toLocal8Bit().constData());
    }
}

// Idempotent shutdown: set the stop flag, wake the worker and join it so all
// queued lines are flushed to disk before the process exits. Registered via
// std::atexit, which covers every exit path of main() (including the early
// single-instance and LoadSettings returns) and runs before static
// destructors, so g_logFile/g_logStream are still alive.
static void log_shutdown()
{
    static std::atomic<bool> s_done{ false };
    bool expected = false;
    if (!s_done.compare_exchange_strong(expected, true))
        return;
    g_logQueueStop.store(true, std::memory_order_relaxed);
    g_logQueueCvar.notify_all();
    if (g_logWorkerThread.joinable())
        g_logWorkerThread.join();
}

static void log_handler(QtMsgType type, const QMessageLogContext& context, const QString& msg)
{
    Q_UNUSED(context);
    const char* level = "info";
    switch (type)
    {
    case QtDebugMsg:    level = "DEBUG   "; break;
    case QtInfoMsg:     level = "INFO    "; break;
    case QtWarningMsg:  level = "WARNING "; break;
    case QtCriticalMsg: level = "CRITICAL"; break;
    case QtFatalMsg:    level = "FATAL   "; break;
    }
    const QString line =
        QString("[%1] (%2) %3\n")
            .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz"))
            .arg(level)
            .arg(msg);
    // Producer: enqueue only. All disk I/O happens in the consumer thread,
    // so a stuck hard drive can never freeze the calling thread
    // (UI, WinRT, tracking, ...).
    log_enqueue(line);
}

static bool g_logFileOpen(const QString& path)
{
    Q_UNUSED(path);
    if (!g_logFile.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (!g_logStream)
        {
            g_logStream = new QTextStream(&g_logFile);
            *g_logStream << "\n[SESSION START "
                         << QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz")
                         << "]\n";
            g_logStream->flush();
        }
    }
    return true;
}

// ---------------------------------------------------------------

QString g_cur_version = "15.00";

//---------------------------------------------------------------

int g_max_allowed_hismith_speed;
int g_min_funscript_relative_move;

int g_dt_for_get_cur_speed;
const int g_min_dt_for_set_hismith_speed = 20;

int g_speed_change_delay_from_settings_file;
int g_speed_change_delay;
int g_min_dt_between_speed_changes;
int g_min_dt_start_for_speed_40;
int g_cpu_freezes_timeout;

int g_search_ble_devices_timeout = 5000;

int g_actual_video_pos = 0;
int g_video_cur_actions_end_time = -1;
double g_video_cur_actions_start_pos = 0.0;
bool g_initial_start = true;
double g_d_from_search_start_pos = -360.0;

//YUV:
int g_B_range[3][2];

//YUV:
int g_G_range[3][2];

double g_max_telescopic_motor_rocker_arm_proportions;
double g_min_telescopic_motor_rocker_arm_center_x_proportions;
double g_max_telescopic_motor_rocker_arm_center_x_proportions;

cv::VideoCapture *g_pCapture = NULL;
QString g_req_webcam_name;
int g_webcam_frame_width;
int g_webcam_frame_height;
double g_webcam_fps;
int g_webcam_focus;
int g_webcam_exposure = 0;
int g_webcam_end_to_end_latency = 0;
bool g_webcam_msmf_supported = false;

std::string g_intiface_central_client_url;
int g_intiface_central_client_port;
QString g_linear_actuator_device_name;
int g_active_linear_actuator_type_index = 0;

VideoPlayerTypes g_video_player_type;

QString g_vlc_url;
int g_vlc_port;
QString g_vlc_password;
bool g_is_video_player_time_in_milliseconds = false;

QString g_rvp_url;
int g_rvp_port;

QString g_HereSphere_ip_address;
int g_HereSphere_port;

QString g_hotkey_stop;
QString g_hotkey_pause;
QString g_hotkey_resume;
QString g_hotkey_use_modify_funscript_functions;
QString g_hotkey_funscript_time_shift_up;
QString g_hotkey_funscript_time_shift_down;
QString g_hotkey_max_device_pos_up;
QString g_hotkey_max_device_pos_down;

//---------------------------------------------------------------

QString g_root_dir;
QString g_results_file_path;
QString g_results_file_data;

Client* g_pClient = NULL;
std::vector<DeviceClass> g_myDevices;
DeviceClass* g_pMyDevice = NULL;


bool g_stop_run = false;
bool g_pause = false;
std::atomic<bool> g_update{ false };
std::atomic<bool> g_msg_created{ false };
bool g_was_change_in_use_modify_funscript_functions = false;
bool g_video_freezed = false;

// g_ccxlcx_lh_ratio = (double)(c_cx - l_cx) / (double)max(l_h, l_w)
double g_ccxlcx_lh_ratio = -1.0;
double g_max_ccxlcx_lh_ratio_prev_to_cur_dif = -1.0;

MainWindow* g_pW = NULL;

std::mutex g_update_mutex;
std::mutex g_change_in_use_modify_funscript_functions_mutex;
std::condition_variable g_update_cvar;

bool g_work_in_progress = false;
bool g_runing_funscript_hismith = false;
bool g_runing_funscript_fredorch = false;
bool g_funscript_hismith = false;
bool g_funscript_fredorch = false;

int g_avg_time_delay = 0;

int g_save_images = true;

bool g_modify_funscript = false;

// "[0.25:0.38|0.75:0.62],[0.25:0.12|0.75:0.87],[unchanged]"; // [fast:slow:fast],[slow:fast:slow],[unchanged]
QString g_modify_funscript_function_move_variants;

//"[0-200:1],[200-maximum:2];[0-200:1|2],[200-maximum:2];[0-200:random],[200-maximum:2];[0-maximum:random]";
QString g_modify_funscript_function_move_in_out_variants;

// selected variant in g_modify_funscript_function_move_in_out_variants
// it's value should be from 1 to num in g_modify_funscript_function_move_in_out_variants
int g_functions_move_in_out_variant = 1;

int g_hismith_speed_for_set_initial_pos = 5;
int g_min_search_pos_dif = -10;
int g_max_search_pos_dif = 70;

LARGE_INTEGER g_frequency;

//---------------------------------------------------------------

const QString g_winrt_ble = "Direct Bluetooth LE (WinRT)";
const QString g_intiface = "Intiface® Central (Buttplug.io)";
QString g_device_connection_type = g_winrt_ble;

//---------------------------------------------------------------

HighPrecisionTimerGuard g_high_precision_timer_guard;
__int64 g_delta_frame_read_time_vs_video_time = (std::numeric_limits<__int64>::max)();

//-------------------------------------------------------------------------------
// ThreadAffinity globals — see ThreadAffinity.h for the full contract.
// Defined here because main.cpp is the only TU that has access to both
// <windows.h> and Qt. mainwindow.cpp references them via the extern
// declarations in ThreadAffinity.h.
//-------------------------------------------------------------------------------
namespace ThreadAffinity
{
    std::atomic<bool> g_align_to_p_cores = true;   // master switch — default ON
    std::atomic<int>  g_p_core_count     = 0;      // 0 = auto (min(4, hw_concurrency))

    // Tag strings used at every pin-call-site so the user can see, in the
    // diagnostic line, WHICH logical thread just got pinned.
    const char* const kTagUiWorkerMain     = "ui/main (QApplication + WinRT STA pump)";
    const char* const kTagWorkerMainLoop   = "worker (run_funscript/test_hismith/get_performance/get_statistics)";
    const char* const kTagThreadedCapture  = "ThreadedCapture::capture_loop (OpenCV)";
    const char* const kTagThreadedPlayer   = "ThreadedPlayerStatus::status_loop (HTTP poll / TCP socket)";
    const char* const kTagFredorchWorker   = "FredorchF21sController::workerLoop (WinRT BLE GATT frames)";
}
//-------------------------------------------------------------------------------
//---------------------------------------------------------------

ThreadedCapture g_threaded_capture;
ThreadedPlayerStatus g_threaded_player_status;
VideoPlayerStatus g_video_player_status;

//---------------------------------------------------------------

int g_funscript_time_shift_delta_ms = 10;
int g_funscript_time_shift_ms_default = 0;

// Runtime-adjustable time shift for funscript actions (in milliseconds).
// Read by the tracking loop and written from the UI thread.
// Applied dynamically on every read of funscript_data_maped[*].first.
std::atomic<int> g_funscript_time_shift_ms = g_funscript_time_shift_ms_default;

//---------------------------------------------------------------

#define time_diff_in_milliseconds(a, b, c) (((a.QuadPart - b.QuadPart)*(__int64)1000)/c.QuadPart)

//---------------------------------------------------------------

// Dynamic accessor for funscript_data_maped[i].first that reflects the
// current value of g_funscript_time_shift_ms on every invocation.
// funscript_data_maped[i].first itself is NEVER modified (kept pristine).
#define FS_FIRST(i) (funscript_data_maped[i].first + (int)g_funscript_time_shift_ms.load(std::memory_order_relaxed))

//---------------------------------------------------------------

void save_BGR_image(cv::Mat &frame, QString fpath)
{
	if (g_save_images && (!frame.empty()))
	{
		std::vector<uchar> write_data;
		cv::imencode(".bmp", frame, write_data);

		QFile f(fpath);
		if (!f.open(QFile::WriteOnly))
		{
			f.close();
			show_msg(QString("ERROR: failed to open file: %1").arg(fpath));
		}
		QDataStream fs(&f);
		fs.writeRawData((char*)(write_data.data()), write_data.size());
		f.flush();
		f.close();
	}
}

void save_text_to_file(QString fpath, QString text, QFlags<QIODeviceBase::OpenModeFlag> flags)
{
	QFile file(fpath);

	if (!file.open(flags))
	{
		error_msg(QString("ERROR: file [%1] already opened for write or there is another issue").arg(fpath));
	}
	else
	{
		QTextStream ts(&file);

		ts << text;
		file.flush();
		file.close();
	}
}

QString get_cur_time_str()
{
	auto t = std::time(nullptr);
	auto tm = *std::localtime(&t);
	std::ostringstream oss;
	oss << std::put_time(&tm, "%Y.%m.%d_%H.%M.%S");
	QString time_str = oss.str().c_str();
	return time_str;
}

void get_delta_frame_read_time_vs_video_time(__int64 camera_msec, LARGE_INTEGER frame_read_time) {
	__int64 frame_read_time_msec = (frame_read_time.QuadPart * 1000) / g_frequency.QuadPart;
	__int64 current_diff = frame_read_time_msec - camera_msec;
	g_delta_frame_read_time_vs_video_time = (std::min)(g_delta_frame_read_time_vs_video_time, current_diff);
}


void get_new_camera_frame(cv::VideoCapture &capture, cv::Mat& frame, __int64& msec_frame_cur_pos)
{
	static __int64 msec_frame_prev_pos = -1;
	static LARGE_INTEGER frame_read_cur_time;
	static bool res = false;

	if (g_threaded_capture.is_running)
	{
		res = g_threaded_capture.wait_and_get_fresh_frame(frame, msec_frame_cur_pos, frame_read_cur_time);
	}
	else
	{
		do
		{
			res = false;
			if (!capture.read(frame))
			{
				error_msg(QString("ERROR: capture.read(frame) failed"));
				break;
			}
			QueryPerformanceCounter(&frame_read_cur_time);
			msec_frame_cur_pos = capture.get(cv::CAP_PROP_POS_MSEC);
			res = true;
		} while ((msec_frame_cur_pos == msec_frame_prev_pos) &&
			!g_stop_run &&
			!g_pause &&
			!g_was_change_in_use_modify_funscript_functions);
		msec_frame_prev_pos = msec_frame_cur_pos;
	}

	if (res)
	{
		get_delta_frame_read_time_vs_video_time(msec_frame_cur_pos, frame_read_cur_time);
	}
}

int _tmp_cur_hismith_speed_int = 0;

// ---------------------------------------------------------------------------
// Hismith transport dispatcher
//   - "Direct Bluetooth LE (WinRT)"  ->  WinRtBleManager::sendSpeedCommand
//   - "Intiface (Buttplug.io)"       ->  ButtplugClient::sendScalar
//
// set_hismith_speed() is the ONLY entry point that puts a speed command on
// the wire. It reads the currently-selected transport from the UI dropdown
// (ui->DeviceConnectionTypes) every call, so test_hismith/run_funscript/
// get_statistics can freely switch transports at any time.
// ---------------------------------------------------------------------------
inline bool   hismith_uses_ble()
{
	if (!g_pW || !g_pW->ui) return false;
	if (g_pW->ui->DeviceConnectionTypes->currentText() != g_winrt_ble) return false;
	return (g_pW->m_bleManager && g_pW->m_bleManager->isConnected());
}


// ---------------------------------------------------------------------------
// event_pump_pause event-loop-aware delay for the UI thread.
//
// Use INSTEAD of `std::this_thread::sleep_for` when we are on the UI
// thread and we "wait for the motor to mechanically stop" after a BLE
// speed write. The difference: it PUMPS the Windows message loop, which
// is the ONLY way WinRT `Completed` delegates (used by the
// WriteValueAsync completion path inside WinRtBleManager) can fire on
// this STA thread.  Without this pump, the inFlightWrites counter in
// WinRtBleManager never reaches zero and disconnectDevice() reports
// "N writes still in flight after 500ms drain - abandoning".
//
// Safe to call from any thread that owns a Qt event loop context.
// Falls back to a plain sleep if no QApplication is available.
// ---------------------------------------------------------------------------
void event_pump_pause(int ms_total, int ms_tick)
{
    if (ms_total <= 0) return;
    const auto t0  = std::chrono::steady_clock::now();
    const auto end = t0 + std::chrono::milliseconds(ms_total);
    if (!QCoreApplication::instance())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms_total));
        return;
    }
    while (std::chrono::steady_clock::now() < end)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, ms_tick);
    }
}

inline bool hismith_is_connected()
{
	if (!g_pW) return false;
	if (g_pW->ui && g_pW->ui->DeviceConnectionTypes->currentText() == g_winrt_ble)
	{
		return (g_pW->m_bleManager && g_pW->m_bleManager->isConnected());
	}
	return (g_pClient && g_pMyDevice);
}

double set_hismith_speed(double speed)
{
	double res_speed = -1.0;

	if (hismith_uses_ble())
	{
		int speed_int = speed > 0 ? speed * 100.0 : 0;
		if (speed_int > g_max_allowed_hismith_speed) speed_int = g_max_allowed_hismith_speed;
		if (speed_int < 0)                           speed_int = 0;
		_tmp_cur_hismith_speed_int = speed_int;
		res_speed = (double)speed_int / 100.0;
		g_pW->m_bleManager->sendSpeedCommand((uint8_t)speed_int);
		return res_speed;
	}

	if (g_pClient && g_pMyDevice)
	{
		int speed_int = speed > 0 ? speed * 100.0 : 0;
		if (speed_int > g_max_allowed_hismith_speed)
		{
			speed_int = g_max_allowed_hismith_speed;
		}
		_tmp_cur_hismith_speed_int = speed_int;
		res_speed = (double)speed_int / 100.0;
		g_pClient->sendScalar(*g_pMyDevice, res_speed);
	}

	return res_speed;
}

void draw_text(QString text, cv::Mat &frame, int x1 = -1, int y1 = -1, int x2 = -1, int y2 = -1)
{
	int fontFace = cv::FONT_HERSHEY_SIMPLEX;
	double fontScale = 1;
	int thickness = 4;
	int width = frame.cols;
	int height = frame.rows;
	int y_offset = 5;

	for (QString& line : text.split('\n'))
	{
		int baseline = 0;
		cv::Size textSize = cv::getTextSize(line.toStdString(), fontFace,
			fontScale, thickness, &baseline);
		baseline += thickness;

		// center the text
		cv::Point textOrg((width - textSize.width) / 2, y_offset + textSize.height + thickness);

		cv::putText(frame, line.toStdString(), textOrg, fontFace, fontScale,
			cv::Scalar(0, 0, 0), thickness, cv::LINE_AA);
		cv::putText(frame, line.toStdString(), textOrg, fontFace, fontScale,
			cv::Scalar(255, 255, 255), thickness - 2, cv::LINE_AA);

		y_offset += textSize.height + (2*thickness) + 5;
	}

	if (x1 != -1)
	{
		cv::rectangle(frame, cv::Point(x1, y1), cv::Point(x2, y2), cv::Scalar(0, 0, 255));
	}
}

void show_frame_in_cv_window(cv::String wname, cv::Mat &frame)
{
	cv::namedWindow(wname, cv::WINDOW_NORMAL);
	cv::setWindowProperty(wname, cv::WND_PROP_TOPMOST, 1);
	cv::imshow(wname, frame);
	cv::Size s = frame.size();
	cv::resizeWindow(wname, s);
	int sw = (int)GetSystemMetrics(SM_CXSCREEN);
	int sh = (int)GetSystemMetrics(SM_CYSCREEN);
	cv::moveWindow(wname, (sw - s.width) / 2, (sh - s.height) / 2);
}

void error_msg(QString msg, cv::Mat* p_frame, cv::Mat* p_frame_upd, cv::Mat *p_prev_frame, int x1, int y1, int x2, int y2)
{
	g_stop_run = true;

	show_msg("", 0, MessageType::Clean);

	g_ccxlcx_lh_ratio = -1.0;
	g_max_ccxlcx_lh_ratio_prev_to_cur_dif = -1.0;

	disconnect_from_hismith();
	g_pW->disconnect_from_fredorch();

	g_results_file_data += QString("\nerror_msg:\n") + msg + QString("\n");

	auto t = std::time(nullptr);
	auto tm = *std ::localtime(&t);
	std::ostringstream oss;
	oss << std::put_time(&tm, "%Y.%m.%d_%H.%M.%S");
	QString time_str = oss.str().c_str();
	cv::Mat* p_draw_frame = p_frame_upd ? p_frame_upd : p_frame;

	if (p_frame)
	{
		save_BGR_image(*p_frame, g_root_dir + "\\error_data\\" + time_str + "_frame_orig.bmp");
	}

	if (p_prev_frame)
	{
		save_BGR_image(*p_prev_frame, g_root_dir + "\\error_data\\" + time_str + "_frame_prev.bmp");
	}

	if (p_draw_frame)
	{
		draw_text(msg, *p_draw_frame, x1, y1, x2, y2);
		save_BGR_image(*p_draw_frame, g_root_dir + "\\error_data\\" + time_str + "_frame_draw.bmp");

		show_frame_in_cv_window("Error", *p_draw_frame);
		cv::waitKey(0);
	}
	else
	{
		emit g_pW->errorOccurred(msg);
	}
	cv::destroyAllWindows();
}

void warning_msg(QString msg, QString title)
{
	g_results_file_data += QString("\nwarning_msg:\n") + msg + QString("\n");
	emit g_pW->warningOccurred(msg, title);
}

void show_msg(QString msg, QString title)
{
	emit g_pW->msgOccurred(msg, title);
}

//---------------------------------------------------------------

int get_video_dev_id()
{
	DeviceEnumerator de;

	// Video Devices
	std::map<int, InputDevice> devices = de.getVideoDevicesMap();
	int video_dev_id = -1;

	QString selected_webcam = g_pW->ui->Webcams->itemText(g_pW->ui->Webcams->currentIndex());

	// Print information about the devices
	for (auto const& device : devices) {
		if (selected_webcam == device.second.deviceName.c_str())
		{
			video_dev_id = device.first;
			break;
		}
	}

	if (video_dev_id == -1)
	{
		error_msg(QString("ERROR: Selected webcam is not currently present"));
	}

	return video_dev_id;
}

bool _tmp_got_client_msg;
void callbackFunction(const mhl::Messages msg) {
	_tmp_got_client_msg = true;

	if (msg.messageType == mhl::MessageTypes::DeviceList) {
		std::cout << "Device List callback" << std::endl;
	}
	if (msg.messageType == mhl::MessageTypes::DeviceAdded) {
		std::cout << "Device Added callback" << std::endl;
	}
	if (msg.messageType == mhl::MessageTypes::ServerInfo) {
		std::cout << "Server Info callback" << std::endl;
	}
	if (msg.messageType == mhl::MessageTypes::DeviceRemoved) {
		std::cout << "Device Removed callback" << std::endl;
	}
	if (msg.messageType == mhl::MessageTypes::SensorReading) {
		std::cout << "Sensor Reading callback" << std::endl;
	}
}

inline int pow2(int x)
{
	return x * x;
}

void get_binary_image(cv::Mat &img, int (&range)[3][2], cv::Mat& img_res, int erosion_size)
{
	cv::inRange(img, cv::Scalar( range[0][0], range[1][0], range[2][0] ), cv::Scalar(range[0][1], range[1][1], range[2][1] ), img_res);

	if (erosion_size > 0)
	{
		cv::Mat element = cv::getStructuringElement(cv::MORPH_RECT,
			cv::Size(2 * erosion_size + 1, 2 * erosion_size + 1),
			cv::Point(erosion_size, erosion_size));
		cv::erode(img_res, img_res, element);
	}
}

struct ObjectData {
	int m_minX;
	int m_minY;
	int width;
	int height;
	int m_size;
	cv::Mat* p_labels;
	int m_id;
};

void find_objects(const cv::Mat& mask, std::vector<ObjectData>& result, cv::Mat& labels)
{
	cv::Mat stats, centroids;

	// Call the optimized C++ algorithm for marking connected components
	// connectivity=8 takes into account diagonal touching of points
	int num_labels = cv::connectedComponentsWithStats(mask, labels, stats, centroids, 8, CV_32S);

	result.resize(num_labels - 1);

	// Index 0 is always a black background, we completely ignore it (start with i = 1)
	for (int i = 1; i < num_labels; ++i)
	{
		ObjectData &obj = result[i - 1];
		obj.m_id = i;
		obj.p_labels = &labels;
		obj.m_size = stats.at<int>(i, cv::CC_STAT_AREA);
		obj.m_minX = stats.at<int>(i, cv::CC_STAT_LEFT);
		obj.m_minY = stats.at<int>(i, cv::CC_STAT_TOP);
		obj.width = stats.at<int>(i, cv::CC_STAT_WIDTH);
		obj.height = stats.at<int>(i, cv::CC_STAT_HEIGHT);
	}
}

void get_rotated_rect(ObjectData& figure, cv::RotatedRect& rot_rect)
{
	cv::Rect obj_roi(figure.m_minX, figure.m_minY, figure.width, figure.height);
	cv::Mat labels_roi = (*figure.p_labels)(obj_roi);
	cv::Mat obj_mask = (labels_roi == figure.m_id);
	std::vector<cv::Point> points;
	cv::findNonZero(obj_mask, points);
	rot_rect = cv::minAreaRect(points);
	rot_rect.center.x += static_cast<float>(figure.m_minX);
	rot_rect.center.y += static_cast<float>(figure.m_minY);
	//// rot_rect.center
	//// rot_rect.size
	//// rot_rect.angle
}

bool get_lines_intersection(const cv::Point2f& p1, const cv::Point2f& p2,
	const cv::Point2f& p3, const cv::Point2f& p4,
	cv::Point2f& intersection) {
	// Direction vectors of the lines
	cv::Point2f d1 = p2 - p1;
	cv::Point2f d2 = p4 - p3;

	// 2D cross product (determinant)
	float cross = d1.x * d2.y - d1.y * d2.x;

	// If the determinant is close to zero, the lines are parallel or collinear
	if (std::abs(cross) < 1e-6f) {
		return false;
	}

	cv::Point2f d3 = p3 - p1;
	float t = (d3.x * d2.y - d3.y * d2.x) / cross;

	// Calculate the intersection point coordinates
	intersection = p1 + d1 * t;
	return true;
}

int get_right_edge_idx(cv::Point2f (&vertices)[4], bool by_longest_edge)
{
	float dy0 = cv::norm(vertices[0] - vertices[1]);
	float dy1 = cv::norm(vertices[1] - vertices[2]);
	int vert_idx = by_longest_edge ? ((dy0 > dy1) ? 0 : 1) : ((dy0 < dy1) ? 0 : 1);

	int opp_idx = (vert_idx + 2) % 4;
	float sum_x1 = vertices[vert_idx].x + vertices[(vert_idx + 1) % 4].x;
	float sum_x2 = vertices[opp_idx].x + vertices[(opp_idx + 1) % 4].x;
	int right_edge_idx = (sum_x2 > sum_x1) ? opp_idx : vert_idx;
	return right_edge_idx;
}

struct FredorchRodTracker
{
	bool  calibrated = false;
	float vh0 = 0.0f;   // Initial length of the vertical body edge (90 mm)
	float s1_0 = 0.0f;   // Initial distance from body edge to left mark at zero position
	float d0 = 0.0f;   // Initial distance between left and right marks (50 mm reference)
	float d_prev = 0.0f;
	double prev_pos_mm = 0.0;

	// 1. Call once at startup when the rod is parked at position 0
	bool calibrateZero(const cv::Point2f& v_int_p, int v_h,
		const cv::Point2f& l_int_p, const cv::Point2f& r_int_p)
	{
		const float s1 = static_cast<float>(cv::norm(l_int_p - v_int_p));
		const float d = static_cast<float>(cv::norm(r_int_p - l_int_p));

		if (v_h <= 1 || d <= 1.0f) {
			return false;
		}

		vh0 = static_cast<float>(v_h);
		s1_0 = s1;
		d0 = d;
		d_prev = d;
		prev_pos_mm = 0.0;
		calibrated = true;
		return true;
	}

	// 2. Call on every frame; writes estimated position [0.0f .. 150.0f] to out_pos_mm.
	//    Returns false if mark spacing deviates > 30% (tracking lost / occluded -> trigger safety stop).
	bool updatePositionMm(const cv::Point2f& v_int_p, int v_h,
		const cv::Point2f& l_int_p, const cv::Point2f& r_int_p,
		double& out_pos_mm)
	{
		if (!calibrated || v_h <= 1) {
			return false;
		}

		// Camera distance zoom factor derived from the 90 mm vertical body edge
		const float k_zoom = static_cast<float>(v_h) / vh0;
		const float k_zoom_err = std::abs(k_zoom - 1.0f);
		const float d_exp = d0 * k_zoom;

		// Collinear distances along the rod axis (v_int_p -> l_int_p -> r_int_p)
		const float s1 = static_cast<float>(cv::norm(l_int_p - v_int_p));
		const float d_curr = static_cast<float>(cv::norm(r_int_p - l_int_p));

		// Sanity check: if mark distance or distance zoom factor deviates by more than 30%,
		// tracking is unreliable
		const float d_exp_err = std::abs(d_exp - d_curr) / d_exp;
		const float d_err = std::abs(d_curr - d_prev) / d_curr;
		if (k_zoom_err > 0.30f || d_exp_err > 0.30f || d_err > 0.20f || d_curr <= 1.0f) {
			return false;
		}
		d_prev = d_curr;

		// Net displacement of the left mark relative to the calibrated zero (in pixels)
		const float delta_s = s1 - (s1_0 * k_zoom);

		// Estimate #1: body-scaled zero reference
		const float p_body = delta_s / (d_exp / 50.0f);

		// Estimate #2: local mark spacing
		const float p_marks = delta_s / (d_curr / 50.0f);

		// Simple 50/50 blend (no clamping so turnaround peaks below 0 or above 150 stay sharp)
		const double p_final = 0.5 * (p_body + p_marks);
		prev_pos_mm = p_final;
		out_pos_mm = prev_pos_mm;
		return true;
	}
};

FredorchRodTracker g_fredorchrod_tracker;

bool get_fredorchpos_by_image(cv::Mat& frame, double& pos, bool ignore_error = false, bool show_results = false, cv::Mat *p_res_frame = NULL, cv::String title = "Get Fredorch F21S Pos By Image", QString add_data = QString(), bool at_zero = false)
{
	static cv::Mat prev_frame;

	bool res = true;
	cv::Mat img, img_b, labels_b;
	std::vector<ObjectData> figures_b;
	std::vector<ObjectData*> p_figures_b;
	int figures_b_N;

	LARGE_INTEGER start_time, t1, t2, Frequency;
	QueryPerformanceFrequency(&Frequency);

	if (show_results)
	{
		QueryPerformanceCounter(&start_time);
	}

	cv::cvtColor(frame, img, cv::COLOR_BGR2YUV);
	int width = img.cols;
	int height = img.rows;

	get_binary_image(img, g_B_range, img_b, 3);
	find_objects(img_b, figures_b, labels_b);
	figures_b_N = figures_b.size();

	if (figures_b_N > 0)
	{
		p_figures_b.resize(figures_b_N);
		for (int i = 0; i < figures_b_N; i++)
		{
			p_figures_b[i] = &(figures_b[i]);
		}
	}

	if (show_results)
	{
		QueryPerformanceCounter(&t1);
	}

	cv::Point2f v_int_p;
	cv::Point2f l_int_p;
	cv::Point2f r_int_p;
	int v_h;

	// vertical marker on body
	cv::RotatedRect v_rot_rect;
	cv::Point2f v_vertices[4];
	ObjectData* p_best_match_v_figure = NULL;
	int max_size_v = 0;

	// left horizontal marker
	cv::RotatedRect l_rot_rect;
	cv::Point2f l_vertices[4];
	 ObjectData* p_best_match_l_figure = NULL;
	 int max_size_l = 0;

	 // right horizontal marker
	 cv::RotatedRect r_rot_rect;
	 cv::Point2f r_vertices[4];
	 ObjectData* p_best_match_r_figure = NULL;
	 int max_size_r = 0;

	for (int id = 0; id < figures_b_N; id++)
	{
		ObjectData* pFigure = p_figures_b[id];
		int x = pFigure->m_minX, y = pFigure->m_minY, w = pFigure->width, h = pFigure->height;
		int size = pFigure->m_size;

		if ((y > height / 30) && ((y + h / 2) < (3 * height) / 4))
		{
			if (size > max_size_v)
			{
				max_size_v = size;
				p_best_match_v_figure = pFigure;
			}
		}
	}

	if (!p_best_match_v_figure)
	{
		res = false;
	}

	if (res)
	{
		for (int id = 0; id < figures_b_N; id++)
		{
			ObjectData* pFigure = p_figures_b[id];

			if (pFigure == p_best_match_v_figure)
			{
				continue;
			}

			if (pFigure->m_minX > p_best_match_v_figure->m_minX)
			{
				if (pFigure->m_size > max_size_l)
				{
					max_size_l = pFigure->m_size;
					p_best_match_l_figure = pFigure;
				}
			}
		}

		for (int id = 0; id < figures_b_N; id++)
		{
			ObjectData* pFigure = p_figures_b[id];

			if (pFigure == p_best_match_v_figure || pFigure == p_best_match_l_figure)
			{
				continue;
			}

			if (pFigure->m_minX > p_best_match_v_figure->m_minX)
			{
				if (pFigure->m_size > max_size_r)
				{
					max_size_r = pFigure->m_size;
					p_best_match_r_figure = pFigure;
				}
			}
		}

		if (p_best_match_l_figure && p_best_match_r_figure)
		{
			if (p_best_match_l_figure->m_minX > p_best_match_r_figure->m_minX)
			{
				ObjectData* pFigure = p_best_match_l_figure;
				p_best_match_l_figure = p_best_match_r_figure;
				p_best_match_r_figure = pFigure;
			}
		}
		else
		{
			res = false;
		}
	}

	if (res)
	{
		concurrency::parallel_invoke(
			[&p_best_match_v_figure, &v_rot_rect, &v_vertices] {
				get_rotated_rect(*p_best_match_v_figure, v_rot_rect);
				v_rot_rect.points(v_vertices);
			},
			[&p_best_match_l_figure, &l_rot_rect, &l_vertices] {
				cv::RotatedRect rot_rect;
				get_rotated_rect(*p_best_match_l_figure, l_rot_rect);
				l_rot_rect.points(l_vertices);
			},
			[&p_best_match_r_figure, &r_rot_rect, &r_vertices] {
				cv::RotatedRect rot_rect;
				get_rotated_rect(*p_best_match_r_figure, r_rot_rect);
				r_rot_rect.points(r_vertices);
			}
		);
	}

	if (res)
	{
		int right_edge_v_idx = get_right_edge_idx(v_vertices, true);
		v_h = cv::norm(v_vertices[right_edge_v_idx] - v_vertices[(right_edge_v_idx + 1) % 4]);
		res = get_lines_intersection(v_vertices[right_edge_v_idx], v_vertices[(right_edge_v_idx + 1) % 4], l_rot_rect.center, r_rot_rect.center, v_int_p);
	}

	if (res)
	{
		int right_edge_l_idx = get_right_edge_idx(l_vertices, false);
		res = get_lines_intersection(l_vertices[right_edge_l_idx], l_vertices[(right_edge_l_idx + 1) % 4], l_rot_rect.center, r_rot_rect.center, l_int_p);
	}

	if (res)
	{
		int right_edge_r_idx = get_right_edge_idx(r_vertices, false);
		res = get_lines_intersection(r_vertices[right_edge_r_idx], r_vertices[(right_edge_r_idx + 1) % 4], l_rot_rect.center, r_rot_rect.center, r_int_p);
	}

	if (res && at_zero)
	{
		res = g_fredorchrod_tracker.calibrateZero(v_int_p, v_h, l_int_p, r_int_p);
	}

	if (res)
	{
		res = g_fredorchrod_tracker.updatePositionMm(v_int_p, v_h, l_int_p, r_int_p, pos);
	}

	if (res)
	{
		if (show_results && p_res_frame)
		{
			QueryPerformanceCounter(&t2);
			int dt = time_diff_in_milliseconds(t2, start_time, Frequency);
			int dt1 = time_diff_in_milliseconds(t1, start_time, Frequency);

			frame.copyTo(*p_res_frame);

			p_res_frame->setTo(cv::Scalar(255, 0, 0), *p_best_match_v_figure->p_labels == p_best_match_v_figure->m_id);
			p_res_frame->setTo(cv::Scalar(255, 0, 0), *p_best_match_l_figure->p_labels == p_best_match_l_figure->m_id);
			p_res_frame->setTo(cv::Scalar(255, 0, 0), *p_best_match_r_figure->p_labels == p_best_match_r_figure->m_id);

			cv::Scalar v_color(0, 255, 0);
			cv::Scalar l_color(0, 0, 255);
			cv::Scalar r_color(0, 255, 255);
			std::vector<cv::Scalar> colors = { {0, 255, 0}, {0, 0, 255}, {0, 255, 255}, {125, 255, 255} };
			int thickness = 2;

			for (int i = 0; i < 4; ++i) {
				cv::line(*p_res_frame, v_vertices[i], v_vertices[(i + 1) % 4], v_color, thickness, cv::LINE_AA);
				cv::line(*p_res_frame, l_vertices[i], l_vertices[(i + 1) % 4], l_color, thickness, cv::LINE_AA);
				cv::line(*p_res_frame, r_vertices[i], r_vertices[(i + 1) % 4], r_color, thickness, cv::LINE_AA);
			}

			cv::line(*p_res_frame, v_int_p, l_int_p, l_color, thickness, cv::LINE_AA);
			cv::line(*p_res_frame, l_int_p, r_int_p, r_color, thickness, cv::LINE_AA);

			QString text = QString::asprintf("VH: %d pos: %.03f\nperformance data: dt_get_pos_total: %03d dt_get_pos_conversion: %03d",
				v_h, pos, dt, dt1);
			draw_text(text, *p_res_frame);

			show_frame_in_cv_window(title, *p_res_frame);
		}
	}

	return res;
}

struct FredorchFramesData
{
	static const int prev_poss_max_N = 30;
	__int64 msec_video_prev_poss[prev_poss_max_N];
	double prev_poss[prev_poss_max_N];
	int num_prev_poss = 0;
	CurDirection last_dir = CurDirection::unknown;
	double last_move_pos = 0.0;
	__int64 last_move_time_ms = 0;

	static FredorchFramesData& get_instance() {
		static FredorchFramesData inst;
		return inst;
	}

	static void clear() {
		FredorchFramesData& ffd = FredorchFramesData::get_instance();
		ffd.num_prev_poss = 0;
		ffd.last_dir = CurDirection::unknown;
		ffd.last_move_pos = 0.0;
		ffd.last_move_time_ms = 0;
	}
};

struct TurnaroundPeak {
	bool detected = false;
	CurDirection new_dir = CurDirection::unknown;
	int min_peak_time_ms = 0;
	int max_peak_time_ms = 0;
	double pos = 0.0;
};

TurnaroundPeak find_turnaround_peak(const std::pmr::deque<FrameData>& frames_data_history, CurDirection newDir, int expected_peak_time, int max_look_back_ms = g_find_turnaround_expected_peak_time_max_look_back_ms, QString* p_res_details = NULL)
{
	TurnaroundPeak res;
	if (newDir == CurDirection::unknown)
		return res;

	const bool findMax = (newDir == CurDirection::backward);

	double extremeVal = findMax ?  -1000 : 1000;
	int start_time = frames_data_history.back().video_pos_in_ms;
	int end_time = expected_peak_time - max_look_back_ms;

	if (p_res_details)
	{
		*p_res_details += QString("\n\tfind_turnaround_peak: newDir:%1 expected_peak_time:%2 end_time:%3 max_look_back_ms:%4 last_frame_time:%5")
			.arg((int)newDir)
			.arg(VideoTimeToStr(expected_peak_time).c_str())
			.arg(VideoTimeToStr(end_time).c_str())
			.arg(max_look_back_ms)
			.arg(VideoTimeToStr(start_time).c_str());
	}

	for (const auto& frame : frames_data_history | std::views::reverse) {
		const double v = frame.pos;

		if (frame.video_pos_in_ms < end_time)
		{
			break;
		}

		if (findMax ? (v >= extremeVal) : (v <= extremeVal)) {
			if (findMax ? (v > extremeVal) : (v < extremeVal)) {
				res.max_peak_time_ms = frame.video_pos_in_ms;
			}
			extremeVal = v;
			res.min_peak_time_ms = frame.video_pos_in_ms;
		}
	}

	if (res.min_peak_time_ms != 0 && res.max_peak_time_ms != 0)
	{
		res.pos = extremeVal;
		res.detected = true;
	}

	if (p_res_details)
	{
		*p_res_details += QString("\n\tfind_turnaround_peak res: detected:%1 pos:%2 min_peak_time_ms:%3 max_peak_time_ms:%4")
			.arg(res.detected)
			.arg(res.pos)
			.arg(VideoTimeToStr(res.min_peak_time_ms).c_str())
			.arg(VideoTimeToStr(res.max_peak_time_ms).c_str());
	}

	return res;
}

CurDirection get_direction(double noiseThreshold = g_direction_noise_threshold, __int64 maxLookbackMs = g_direction_max_look_back_ms)
{
	FredorchFramesData& ffd = FredorchFramesData::get_instance();

	if (ffd.num_prev_poss < 1)
	{
		return CurDirection::unknown;
	}

	const int lastIdx = ffd.num_prev_poss - 1;
	const double curPos = ffd.prev_poss[lastIdx];
	const __int64 curTime = ffd.msec_video_prev_poss[lastIdx];

	CurDirection detected = CurDirection::unknown;

	{
		double maxVal = curPos;
		double minVal = curPos;

		for (int i = lastIdx - 1; i >= 0; --i)
		{
			if ((curTime - ffd.msec_video_prev_poss[i]) > maxLookbackMs)
			{
				break;
			}

			if (ffd.prev_poss[i] < minVal)
			{
				minVal = ffd.prev_poss[i];
			}

			if (ffd.prev_poss[i] > maxVal)
			{
				maxVal = ffd.prev_poss[i];
			}

			const double diff = curPos - ffd.prev_poss[i];

			if (diff >= noiseThreshold)
			{
				if (curPos == maxVal)
				{
					detected = CurDirection::forward;
				}
				break;
			}
			else if (diff <= -noiseThreshold)
			{
				if (curPos == minVal)
				{
					detected = CurDirection::backward;
				}
				break;
			}
		}
	}

	ffd.last_dir = detected;
	ffd.last_move_pos = curPos;
	ffd.last_move_time_ms = curTime;
	return ffd.last_dir;
}

bool get_fredorch_next_frame_and_cur_direction(cv::VideoCapture& capture, cv::Mat& frame,
	double& cur_pos, __int64& msec_video_cur_pos, CurDirection& cur_direction, QString* p_log_data = NULL,
	bool ignore_error = true, bool show_results = false, cv::Mat* p_res_frame = NULL, cv::String title = cv::String(),
	QString add_data = QString(), bool stop_at_first_error = false,
	bool at_zero = false)
{
	double prev_pos, dpos;
	bool res = false;
	FredorchFramesData& ffd = FredorchFramesData::get_instance();
	QString info_data;

	LARGE_INTEGER start_time, ref_time, cur_time, Frequency;
	int dt = 0;
	QueryPerformanceFrequency(&Frequency);
	QueryPerformanceCounter(&start_time);

	while (!res && dt < 1000)
	{
		if (p_log_data)
		{
			QueryPerformanceCounter(&ref_time);
		}

		get_new_camera_frame(capture, frame, msec_video_cur_pos);

		if (p_log_data)
		{
			QueryPerformanceCounter(&cur_time);
			info_data += QString(" get_new_camera_frame_dt: %1").arg(time_diff_in_milliseconds(cur_time, ref_time, Frequency));
		}

		if (get_fredorchpos_by_image(frame, cur_pos, ignore_error, show_results, p_res_frame, title, add_data, at_zero))
		{
			if (!at_zero)
			{
				dpos = cur_pos - ffd.prev_poss[ffd.num_prev_poss - 1];
				dt = (int)(msec_video_cur_pos - ffd.msec_video_prev_poss[ffd.num_prev_poss - 1]);

				ffd.msec_video_prev_poss[ffd.num_prev_poss] = msec_video_cur_pos;
				ffd.prev_poss[ffd.num_prev_poss] = cur_pos;
				ffd.num_prev_poss++;

				if (ffd.num_prev_poss == ffd.prev_poss_max_N)
				{
					for (int i = 0; i < ffd.num_prev_poss - 1; i++)
					{
						ffd.msec_video_prev_poss[i] = ffd.msec_video_prev_poss[i + 1];
						ffd.prev_poss[i] = ffd.prev_poss[i + 1];
					}
					ffd.num_prev_poss--;
				}

				cur_direction = get_direction();
			}
			else
			{
				ffd.num_prev_poss = 0;
				ffd.msec_video_prev_poss[ffd.num_prev_poss] = msec_video_cur_pos;
				ffd.prev_poss[ffd.num_prev_poss] = cur_pos;
				ffd.num_prev_poss++;
				cur_direction = CurDirection::unknown;
				ffd.last_dir = cur_direction;
				ffd.last_move_pos = cur_pos;
				ffd.last_move_time_ms = msec_video_cur_pos;
			}

			res = true;
		}
		else
		{
			show_msg(QString("WARNING: Failed to get Fredorch position."), 2000, MessageType::Always, false, 0.1);
			QueryPerformanceCounter(&cur_time);
			dt = time_diff_in_milliseconds(cur_time, start_time, Frequency);
		}

		if (stop_at_first_error)
		{
			break;
		}
	}

	if (p_log_data)
	{
		QueryPerformanceCounter(&cur_time);
		*p_log_data += QString("\n\tget_fredorch_next_frame_and_cur_direction: %1").arg(time_diff_in_milliseconds(cur_time, start_time, Frequency)) + info_data;
	}

	return res;
}


// return pos in range: [0;360]
bool get_hismith_pos_by_image(cv::Mat& frame, double& pos, bool ignore_error = false, bool show_results = false, cv::Mat *p_res_frame = NULL, double *p_cur_speed = NULL, cv::String title = "Get Hismith Pos By Image", QString add_data = QString())
{
	static cv::Mat prev_frame;

	bool res = true;
	cv::Mat img, img_b, img_g, labels_b, labels_g, img_right;
	std::vector<ObjectData> figures_b;
	std::vector<ObjectData*> p_figures_b;
	int figures_b_N;
	std::vector<ObjectData> figures_g;

	LARGE_INTEGER start_time, t1, t2, Frequency;
	QueryPerformanceFrequency(&Frequency);

	if (show_results)
	{
		QueryPerformanceCounter(&start_time);
	}

	cv::cvtColor(frame, img, cv::COLOR_BGR2YUV);
	int width = img.cols;
	int height = img.rows;

	concurrency::parallel_invoke(
		[&img, &img_b, width, height] {
			get_binary_image(img, g_B_range, img_b, 3);
		},
		[&img, &img_g, width, height] {
			get_binary_image(img, g_G_range, img_g, 3);
		}
	);

	concurrency::parallel_invoke(
		[&img_b, &img_g, &figures_b, &labels_b, &p_figures_b, &figures_b_N, width, height] {
			img_b = img_b & (~img_g);
			find_objects(img_b, figures_b, labels_b);

			figures_b_N = figures_b.size();

			if (figures_b_N > 0)
			{
				p_figures_b.resize(figures_b_N);
				for (int i = 0; i < figures_b_N; i++)
				{
					p_figures_b[i] = &(figures_b[i]);
				}
			}
		},
		[&img_g, &figures_g, &labels_g, width, height] {
			find_objects(img_g, figures_g, labels_g);
		}
	);

	if (show_results)
	{
		QueryPerformanceCounter(&t1);
	}

	ObjectData* p_best_match_c_figure = NULL;
	int c_x = -1, c_y = -1, c_w = -1, c_h = -1;
	int max_size_c = 0;
	ObjectData* p_best_match_l_figure = NULL;
	int l_x = -1, l_y = -1, l_w = -1, l_h = -1, l_cx = -1, l_cy = -1;
	int max_size_l = 0;
	ObjectData* p_best_match_r_figure = NULL;
	int r_x = -1, r_y = -1, r_w = -1, r_h = -1;
	int max_size_r = 0;
	ObjectData* p_best_match_g_figure = NULL;
	int g_x = -1, g_y = -1, g_w = -1, g_h = -1;
	int max_size_g = 0;

	for (int id = 0; id < figures_b_N; id++)
	{
		ObjectData* pFigure = p_figures_b[id];
		int x = pFigure->m_minX, y = pFigure->m_minY, w = pFigure->width, h = pFigure->height;
		int size = pFigure->m_size;

		if (((x + w) < (2 * width) / 3) && (x < width / 2) && (y > height / 30) && ((y + h / 2) < (3 * height) / 4))
		{
			if (size > max_size_l)
			{
				max_size_l = size;
				p_best_match_l_figure = pFigure;
				l_x = x;
				l_y = y;
				l_w = w;
				l_h = h;
			}
		}
	}

	if (p_best_match_l_figure)
	{
		int l, i, ii, x, y, n, min_y = -1, max_y = -1;
		int size = p_best_match_l_figure->m_size;
		int w = p_best_match_l_figure->width, h = p_best_match_l_figure->height;

		cv::Rect obj_roi(p_best_match_l_figure->m_minX, p_best_match_l_figure->m_minY, w, h);
		cv::Mat labels_roi = (*p_best_match_l_figure->p_labels)(obj_roi);
		cv::Mat obj_mask = (labels_roi == p_best_match_l_figure->m_id);
		uchar* p_mask_data = obj_mask.data;

		if (!obj_mask.isContinuous())
		{
			error_msg("ERROR: obj_mask.isContinuous() == false");
			p_best_match_l_figure = NULL;
			res = false;
		}
		else
		{
			for (y = 0, ii = 0; y < h; y++)
			{
				n = 0;
				for (x = 0; x < w; x++, ii++)
				{
					if (p_mask_data[ii]) n++;
				}

				if (n >= w / 4)
				{
					if (min_y == -1) min_y = y;
					max_y = y;
				}
			}

			if (min_y == -1)
			{
				p_best_match_l_figure = NULL;
			}
			else
			{
				l_y += min_y;
				l_h = max_y - min_y + 1;
				l_cx = l_x + (l_w / 2);
				l_cy = l_y + (l_h / 2);
			}
		}
	}

	if (!p_best_match_l_figure)
	{
		if (!ignore_error)
		{
			cv::Mat frame_upd;
			frame.copyTo(frame_upd);
			frame_upd.setTo(cv::Scalar(255, 0, 0), img_b);
			frame_upd.setTo(cv::Scalar(0, 255, 0), img_g);
			cv::rectangle(frame_upd, cv::Point(0, 0), cv::Point(max(5, ((2 * height) / 15) / 10), (2 * height) / 15), cv::Scalar(0, 255, 0));
			error_msg("ERROR: Failed to find big left vertical border blue color figure\n(min search size in top left green rectangle)", &frame, &frame_upd, NULL, 0, 0, (2 * width) / 3, (3 * height) / 4);
		}
		res = false;
	}
	else
	{
		// sorting b figures by m_minX in order from min to max
		for (int id1 = 0; id1 < figures_b_N - 1; id1++)
		{
			for (int id2 = id1 + 1; id2 < figures_b_N; id2++)
			{
				if (p_figures_b[id2]->m_minX < p_figures_b[id1]->m_minX)
				{
					ObjectData* pFigure = p_figures_b[id1];
					p_figures_b[id1] = p_figures_b[id2];
					p_figures_b[id2] = pFigure;
				}
			}
		}

		for (int id = 0; id < figures_b_N; id++)
		{
			ObjectData* pFigure = p_figures_b[id];
			int x = pFigure->m_minX, y = pFigure->m_minY, w = pFigure->width, h = pFigure->height;
			int rcx = x + (w / 2);
			double wh_ratio = (double)w / (double)h;
			double rcxlcx_lh_ratio = (double)(rcx - l_cx) / (double)max(l_h, l_w);
			int size = pFigure->m_size;

			if (pFigure == p_best_match_l_figure)
			{
				continue;
			}

			if ( (x > l_x + l_w) && (y > height / 30) && (y + h < height - (height / 30)) && wh_ratio > 0.5 && wh_ratio < 2.0 &&
				rcxlcx_lh_ratio > g_max_telescopic_motor_rocker_arm_center_x_proportions)
			{
				if ( (x > r_x) && (size > (2*max_size_r)/3) )
				{
					p_best_match_r_figure = pFigure;
					r_x = x;
					r_y = y;
					r_w = w;
					r_h = h;
					if (size > max_size_r)
					{
						max_size_r = size;
					}
				}
			}
		}

		if (!p_best_match_r_figure)
		{
			if (!ignore_error)
			{
				cv::Mat frame_upd;
				frame.copyTo(frame_upd);
				frame_upd.setTo(cv::Scalar(255, 0, 0), img_b);
				frame_upd.setTo(cv::Scalar(0, 255, 0), img_g);
				int min_rcx = l_cx + (int)(g_max_telescopic_motor_rocker_arm_center_x_proportions * (double)max(l_h, l_w));
				cv::line(frame_upd, cv::Point(min_rcx, 0), cv::Point(min_rcx, height - 1), cv::Scalar(0, 0, 255), 5);

				error_msg(QString("ERROR: Failed to find big right blue color figure\n"
					"It should be located righter then red vertical line\n"
					"according settings max_telescopic_motor_rocker_arm_center_x_proportions:%3\n")
					.arg(g_max_telescopic_motor_rocker_arm_center_x_proportions),
					&frame, &frame_upd, NULL, l_x + ((3 * l_h) / 2), l_y - (l_h / 2), width, l_y + ((4 * l_h) / 2));
			}
			res = false;
		}
		else
		{
			int min_cw = 5;
			int min_sy = min(l_y, r_y);
			int max_sy = max(l_y + l_h, r_y + r_h);

			for (int id = 0; id < figures_b_N; id++)
			{
				ObjectData* pFigure = p_figures_b[id];
				int x = pFigure->m_minX, y = pFigure->m_minY, w = pFigure->width, h = pFigure->height;
				int size = pFigure->m_size;

				if ((pFigure == p_best_match_l_figure) || (pFigure == p_best_match_r_figure))
				{
					continue;
				}

				if ( (x > l_x + l_w) && (x + w < r_x) && (y + h >= min_sy) && (y <= max_sy) && (w >= min_cw) )
				{
					if (size > max_size_c)
					{
						max_size_c = size;
						p_best_match_c_figure = pFigure;
					}
				}
			}

			int r_cx = r_x + (r_w / 2);
			int r_cy = r_y + (r_h / 2);
			int c_cx;
			int c_cy;

			double ccxlcx_lh_ratio_prev = g_ccxlcx_lh_ratio;

			if (r_cx == l_cx)
			{
				if (!ignore_error)
				{
					cv::Mat frame_upd;
					frame.copyTo(frame_upd);
					frame_upd.setTo(cv::Scalar(255, 0, 0), img_b);
					frame_upd.setTo(cv::Scalar(0, 255, 0), img_g);
					cv::rectangle(frame_upd, cv::Rect(l_x, l_y, l_w, l_h), cv::Scalar(0, 0, 255), 3);
					cv::circle(frame_upd, cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), int(max(r_w / 2, r_h / 2)), cv::Scalar(0, 0, 255), 3);
					error_msg(QString("ERROR: unexpected issue, centers of left and right blue figures are same\n"), &frame, &frame_upd);
				}
				res = false;
			}
			else
			{
				if (p_best_match_c_figure == NULL)
				{
					if (g_ccxlcx_lh_ratio > 0)
					{
						add_data = QString("[CENTER_POSITION_WAS_RESTORED_BY_PREVIOUS_DATA]\n") + add_data;

						c_cx = l_cx + (int)(g_ccxlcx_lh_ratio * (double)l_h);
						c_w = max(r_w, r_h);
						c_h = c_w;
						c_x = c_cx - (c_w / 2);
						c_cy = l_cy + (((r_cy - l_cy) * (c_cx - l_cx)) / (r_cx - l_cx));
						c_y = c_cy - (c_h / 2);
					}
					else
					{
						if (!ignore_error)
						{
							cv::Mat frame_upd;
							frame.copyTo(frame_upd);
							frame_upd.setTo(cv::Scalar(255, 0, 0), img_b);
							frame_upd.setTo(cv::Scalar(0, 255, 0), img_g);
							cv::rectangle(frame_upd, cv::Rect(l_x, l_y, l_w, l_h), cv::Scalar(0, 0, 255), 3);
							cv::circle(frame_upd, cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), int(max(r_w / 2, r_h / 2)), cv::Scalar(0, 0, 255), 3);
							error_msg(QString("ERROR: failed to get telescopic motor rocker arm center x position\n"), &frame, &frame_upd);
						}
						res = false;
					}
				}
				else
				{
					// get vector between centers of the left and right blue figures
					int v1_x = r_cx - l_cx;
					int v1_y = r_cy - l_cy;
					int l, ii, x, y, v2_x, v2_y, x_projection;
					int min_x_projection = width, max_x_projection = -1;
					int v1_vec_len_pow2 = (v1_x * v1_x) + (v1_y * v1_y);

					{
						cv::Rect obj_roi(p_best_match_c_figure->m_minX, p_best_match_c_figure->m_minY, p_best_match_c_figure->width, p_best_match_c_figure->height);
						cv::Mat labels_roi = (*p_best_match_c_figure->p_labels)(obj_roi);
						cv::Mat obj_mask = (labels_roi == p_best_match_c_figure->m_id);
						uchar* p_mask_data = obj_mask.data;

						if (!obj_mask.isContinuous())
						{
							error_msg("ERROR: obj_mask.isContinuous() == false");
							res = false;
						}
						else
						{
							for (l = 0; l < p_best_match_c_figure->width * p_best_match_c_figure->height; l++)
							{
								if (p_mask_data[l])
								{
									// getting c_figure point position
									x = p_best_match_c_figure->m_minX + (l % p_best_match_c_figure->width);
									y = p_best_match_c_figure->m_minY + (l / p_best_match_c_figure->width);

									// get v2 vector between center of the left blue figure and c_figure point position
									v2_x = x - l_cx;
									v2_y = y - l_cy;

									// getting x coordinate of projection of v2 vector on v1 vector by using scalar product of v1 and v2 vectors
									// it should be == l_cx + (v1_x*(v2_vec,v1_vec)/(v1_vec_len_pow2))
									x_projection = l_cx + ((v1_x * ((v1_x * v2_x) + (v1_y * v2_y))) / v1_vec_len_pow2);

									if (x_projection < min_x_projection)
									{
										min_x_projection = x_projection;
									}

									if (x_projection > max_x_projection)
									{
										max_x_projection = x_projection;
									}
								}
							}
						}
					}

					if (res)
					{
						c_cx = (min_x_projection + max_x_projection) / 2;
						c_cy = l_cy + (((r_cy - l_cy) * (c_cx - l_cx)) / (r_cx - l_cx));
						c_w = c_h = max(r_w, r_h);
						c_x = c_cx - (c_w / 2);
						c_y = c_cy - (c_h / 2);

						g_ccxlcx_lh_ratio = (double)(c_cx - l_cx) / (double)max(l_h, l_w);

						if ((g_ccxlcx_lh_ratio < g_min_telescopic_motor_rocker_arm_center_x_proportions) ||
							(g_ccxlcx_lh_ratio > g_max_telescopic_motor_rocker_arm_center_x_proportions))
						{
							if (!ignore_error)
							{
								cv::Mat img_res;
								frame.copyTo(img_res);

								img_res.setTo(cv::Scalar(255, 0, 0), *p_best_match_l_figure->p_labels == p_best_match_l_figure->m_id);
								img_res.setTo(cv::Scalar(255, 255, 0), *p_best_match_r_figure->p_labels == p_best_match_r_figure->m_id);
								img_res.setTo(cv::Scalar(255, 0, 255), *p_best_match_c_figure->p_labels == p_best_match_c_figure->m_id);

								cv::rectangle(img_res, cv::Rect(l_x, l_y, l_w, l_h), cv::Scalar(0, 0, 255), 3);
								cv::circle(img_res, cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), int(max(r_w / 2, r_h / 2)), cv::Scalar(0, 0, 255), 3);
								cv::circle(img_res, cv::Point(c_x + int(c_w / 2), c_y + int(c_h / 2)), int(max(c_w / 2, c_h / 2)), cv::Scalar(0, 0, 255), 3);

								cv::line(img_res, cv::Point(c_cx, c_cy - int(c_h / 4)), cv::Point(c_cx, c_cy + int(c_h / 4)), cv::Scalar(0, 170, 0), 5);
								cv::line(img_res, cv::Point(l_x + int(l_w / 2), l_y + int(l_h / 2)), cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), cv::Scalar(0, 170, 0), 5);

								error_msg(QString("ERROR: got strange center position:\n"
									"telescopic_motor_rocker_arm_center_x_proportions:%1\n"
									"min_telescopic_motor_rocker_arm_center_x_proportions:%2\n"
									"max_telescopic_motor_rocker_arm_center_x_proportions:%3\n")
									.arg(g_ccxlcx_lh_ratio)
									.arg(g_min_telescopic_motor_rocker_arm_center_x_proportions)
									.arg(g_max_telescopic_motor_rocker_arm_center_x_proportions),
									&frame, &img_res);
							}
							res = false;
						}
						else
						{
							if (ccxlcx_lh_ratio_prev > 0)
							{
								double dif = (max(g_ccxlcx_lh_ratio, ccxlcx_lh_ratio_prev) / min(g_ccxlcx_lh_ratio, ccxlcx_lh_ratio_prev) - 1.0) * 100.0;

								if (dif > g_max_ccxlcx_lh_ratio_prev_to_cur_dif)
								{
									g_max_ccxlcx_lh_ratio_prev_to_cur_dif = dif;
								}

								// more then 20%
								if (dif > 20.0)
								{
									if (!ignore_error)
									{
										cv::Mat img_res;
										frame.copyTo(img_res);

										img_res.setTo(cv::Scalar(255, 0, 0), *p_best_match_l_figure->p_labels == p_best_match_l_figure->m_id);
										img_res.setTo(cv::Scalar(255, 255, 0), *p_best_match_r_figure->p_labels == p_best_match_r_figure->m_id);
										img_res.setTo(cv::Scalar(255, 0, 255), *p_best_match_c_figure->p_labels == p_best_match_c_figure->m_id);

										{
											int c_cx_exp = l_cx + (int)(ccxlcx_lh_ratio_prev * (double)l_h);
											int c_w_exp = max(r_w, r_h);
											int c_h_exp = c_w_exp;
											int c_x_exp = c_cx_exp - (c_w_exp / 2);
											int c_cy_exp = l_cy + (((r_cy - l_cy) * (c_cx_exp - l_cx)) / (r_cx - l_cx));
											int c_y_exp = c_cy_exp - (c_h_exp / 2);
											cv::circle(img_res, cv::Point(c_x_exp + int(c_w_exp / 2), c_y_exp + int(c_h_exp / 2)), int(max(c_w_exp / 2, c_h_exp / 2)), cv::Scalar(0, 255, 255), 2);
											cv::line(img_res, cv::Point(c_cx_exp, c_cy_exp - int(c_h_exp / 4)), cv::Point(c_cx_exp, c_cy_exp + int(c_h_exp / 4)), cv::Scalar(0, 255, 255), 2);
										}

										cv::rectangle(img_res, cv::Rect(l_x, l_y, l_w, l_h), cv::Scalar(0, 0, 255), 3);
										cv::circle(img_res, cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), int(max(r_w / 2, r_h / 2)), cv::Scalar(0, 0, 255), 3);
										cv::circle(img_res, cv::Point(c_x + int(c_w / 2), c_y + int(c_h / 2)), int(max(c_w / 2, c_h / 2)), cv::Scalar(0, 0, 255), 3);

										cv::line(img_res, cv::Point(c_cx, c_cy - int(c_h / 4)), cv::Point(c_cx, c_cy + int(c_h / 4)), cv::Scalar(0, 170, 0), 5);
										cv::line(img_res, cv::Point(l_x + int(l_w / 2), l_y + int(l_h / 2)), cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), cv::Scalar(0, 170, 0), 5);

										error_msg(QString("ERROR: got strange center position of rocker arm rotation:\n"
											"center position is different from previously obtained with diff: %1\%\n")
											.arg(dif),
											&frame, &img_res, &prev_frame);
									}
									res = false;
								}
							}

							frame.copyTo(prev_frame);
						}
					}
				}

				if (res)
				{
					for (int id = 0; id < figures_g.size(); id++)
					{
						ObjectData* pFigure = &(figures_g[id]);
						int x = pFigure->m_minX, y = pFigure->m_minY, w = pFigure->width, h = pFigure->height;
						int size = pFigure->m_size;

						int g_to_c_distance_pow2 = pow2((x + (w / 2)) - c_cx) + pow2((y + (h / 2)) - c_cy);
						int g_to_r_distance_pow2 = pow2((x + (w / 2)) - r_cx) + pow2((y + (h / 2)) - r_cy);

						if (g_to_r_distance_pow2 > 0)
						{
							if ((double)g_to_c_distance_pow2 / g_to_r_distance_pow2 <= g_max_telescopic_motor_rocker_arm_proportions * g_max_telescopic_motor_rocker_arm_proportions)
							{
								if (size > max_size_g)
								{
									max_size_g = size;
									p_best_match_g_figure = pFigure;
									g_x = x;
									g_y = y;
									g_w = w;
									g_h = h;
								}
							}
						}
					}

					if (!p_best_match_g_figure)
					{
						if (!ignore_error)
						{
							cv::Mat frame_upd;
							frame.copyTo(frame_upd);
							frame_upd.setTo(cv::Scalar(255, 0, 0), img_b);
							frame_upd.setTo(cv::Scalar(0, 255, 0), img_g);
							error_msg("ERROR: Failed to find green color figure", &frame, &frame_upd, NULL, l_x, min(l_y, r_y), r_x, min(l_y + l_h, r_y + r_h));
						}
						res = false;
					}
					else
					{
						int g_cx = g_x + (g_w / 2), g_cy = g_y + (g_h / 2);

						double g_to_c_distance = sqrt((double)(pow2(g_cx - c_cx) + pow2(g_cy - c_cy)));
						double r_to_c_distance = sqrt((double)(pow2(r_cx - c_cx) + pow2(r_cy - c_cy)));

						if (g_to_c_distance * r_to_c_distance == 0)
						{
							if (!ignore_error)
							{
								cv::Mat frame_upd;
								frame.copyTo(frame_upd);
								frame_upd.setTo(cv::Scalar(255, 0, 0), img_b);
								frame_upd.setTo(cv::Scalar(0, 255, 0), img_g);
								error_msg("ERROR: unexpected issue: g_to_c_distance * r_to_c_distance == 0", &frame, &frame_upd);
							}
							res = false;
						}
						else
						{
							int g_to_c_cx = g_cx - c_cx;
							int g_to_c_cy_inv = -(g_cy - c_cy);

							int r_to_c_cx = r_cx - c_cx;
							int r_to_c_cy_inv = -(r_cy - c_cy);

							// From scalar vector multiplication a_vec * b_vac
							// cos(alpha) = (a_x*b_x + a_y*b_y)/|a|*|b|
							// std::acos return: [0, M_PI] aacording https://en.cppreference.com/w/cpp/numeric/math/acos
							double alpha = std::acos((double)((g_to_c_cx * r_to_c_cx) + (g_to_c_cy_inv * r_to_c_cy_inv)) / (g_to_c_distance * r_to_c_distance));

							// From cross product (vector product of vectors) [a_vec * b_vac]
							// [a_vec * b_vac] = ax*by-ay*bx
							int cross_product = g_to_c_cx * r_to_c_cy_inv - g_to_c_cy_inv * r_to_c_cx;

							if (cross_product >= 0)
							{
								pos = (double)((M_PI - alpha) * 180.0) / M_PI;
							}
							else
							{
								pos = (double)((M_PI + alpha) * 180.0) / M_PI;
							}

							res = true;

							if (show_results)
							{
								QueryPerformanceCounter(&t2);
								int dt = time_diff_in_milliseconds(t2, start_time, Frequency);
								int dt1 = time_diff_in_milliseconds(t1, start_time, Frequency);

								cv::Mat img_res = frame.clone();

								img_res.setTo(cv::Scalar(255, 0, 0), *p_best_match_l_figure->p_labels == p_best_match_l_figure->m_id);
								img_res.setTo(cv::Scalar(255, 0, 0), *p_best_match_r_figure->p_labels == p_best_match_r_figure->m_id);
								img_res.setTo(cv::Scalar(255, 0, 0), *p_best_match_c_figure->p_labels == p_best_match_c_figure->m_id);
								img_res.setTo(cv::Scalar(0, 255, 0), *p_best_match_g_figure->p_labels == p_best_match_g_figure->m_id);

								if (ccxlcx_lh_ratio_prev > 0)
								{
									int c_cx_exp = l_cx + (int)(ccxlcx_lh_ratio_prev * (double)l_h);
									int c_w_exp = max(r_w, r_h);
									int c_h_exp = c_w_exp;
									int c_x_exp = c_cx_exp - (c_w_exp / 2);
									int c_cy_exp = l_cy + (((r_cy - l_cy) * (c_cx_exp - l_cx)) / (r_cx - l_cx));
									int c_y_exp = c_cy_exp - (c_h_exp / 2);
									cv::rectangle(img_res, cv::Rect(c_x_exp, c_y_exp, c_w_exp, c_h_exp), cv::Scalar(0, 255, 255), 1);
								}

								cv::rectangle(img_res, cv::Rect(l_x, l_y, l_w, l_h), cv::Scalar(0, 0, 255), 3);
								cv::circle(img_res, cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), int(max(r_w / 2, r_h / 2)), cv::Scalar(0, 0, 255), 3);
								cv::circle(img_res, cv::Point(c_x + int(c_w / 2), c_y + int(c_h / 2)), int(max(c_w / 2, c_h / 2)), cv::Scalar(0, 0, 255), 3);
								cv::circle(img_res, cv::Point(g_x + int(g_w / 2), g_y + int(g_h / 2)), int(max(g_w / 2, g_h / 2)), cv::Scalar(0, 0, 255), 3);

								cv::line(img_res, cv::Point(c_x + int(c_w / 2), c_y + int(c_h / 2)), cv::Point(g_x + int(g_w / 2), g_y + int(g_h / 2)), cv::Scalar(0, 170, 0), 5);
								cv::line(img_res, cv::Point(l_x + int(l_w / 2), l_y + int(l_h / 2)), cv::Point(r_x + int(r_w / 2), r_y + int(r_h / 2)), cv::Scalar(0, 170, 0), 5);

								int cur_speed = -1;
								int dt_get_speed = -1;
								if (p_cur_speed)
								{
									cur_speed = *p_cur_speed;
								}

								double g_to_c_distance = (int)sqrt((double)(pow2(g_cx - c_cx) + pow2(g_cy - c_cy)));
								double g_to_r_distance = (int)sqrt((double)(pow2(g_cx - r_cx) + pow2(g_cy - r_cy)));
								double telescopic_motor_rocker_arm_proportions = g_to_r_distance > 0 ? g_to_c_distance / g_to_r_distance : 0;

								QString text = QString::asprintf("%s" "pos: %.03f cur_speed: %d device_speed_change_delay: %d\ntelescopic_motor_rocker_arm_proportions: %.03f\ntelescopic_motor_rocker_arm_center_x_proportions: %.03f max_prev_to_cur_dif: %.02f\%\nperformance data: dt_get_pos_total: %03d dt_get_pos_conversion: %03d", add_data.toStdString().c_str(), pos, cur_speed, g_speed_change_delay, telescopic_motor_rocker_arm_proportions, g_ccxlcx_lh_ratio, g_max_ccxlcx_lh_ratio_prev_to_cur_dif, dt, dt1);

								draw_text(text, img_res);

								if (p_res_frame)
								{
									img_res.copyTo(*p_res_frame);
								}

								show_frame_in_cv_window(title, img_res);
							}
						}
					}
				}
			}
		}
	}

	return res;
}

cv::String VideoTimeToStr(__int64 pos)
{
	cv::String str;
	int hour, min, sec, msec, val;

	val = (int)(pos / 1000); // seconds
	msec = pos - ((__int64)val * (__int64)1000);
	hour = val / 3600;
	val -= hour * 3600;
	min = val / 60;
	val -= min * 60;
	sec = val;

	str = cv::format("%d:%02d:%02d:%03d", hour, min, sec, msec);

	return str;
}

int get_loc(double pos)
{
	int loc = 0;

	if (pos < 0.0)
	{
		pos += 360.0;
	}

	if ((pos >= 45.0) && (pos < (90.0 + 45.0)))
	{
		loc = 1;
	}
	else if ((pos >= (90.0 + 45.0)) && (pos < (180.0 + 45.0)))
	{
		loc = 2;
	}
	else if ((pos >= (180.0 + 45.0)) && (pos < (270.0 + 45.0)))
	{
		loc = 3;
	}

	return loc;
}

void test_err_frame(QString fpath)
{
	cv::Mat data;
	QFile f(fpath);
	if (!f.open(QIODevice::ReadOnly)) return;
	QByteArray blob = f.readAll();
	size_t size = blob.size();
	data.reserveBuffer(size);
	memcpy(data.data, blob.data(), size);
	cv::Mat frame = cv::imdecode(data, cv::IMREAD_COLOR); // load in BGR format

	g_save_images = false;

	double pos;
	get_hismith_pos_by_image(frame, pos, false, true);

	cv::String title("Test Error Frame");
	cv::namedWindow(title, 1);
	cv::setWindowProperty(title, cv::WND_PROP_TOPMOST, 1);
	int sw = (int)GetSystemMetrics(SM_CXSCREEN);
	int sh = (int)GetSystemMetrics(SM_CYSCREEN);
	cv::moveWindow(title, (sw - g_webcam_frame_width) / 2, (sh - g_webcam_frame_height) / 2);

	int B_range[3][2];
	int G_range[3][2];
	std::copy(&g_B_range[0][0], &g_B_range[0][0] + 3 * 2, &B_range[0][0]);
	std::copy(&g_G_range[0][0], &g_G_range[0][0] + 3 * 2, &G_range[0][0]);

	while (1)
	{
		int width = frame.cols;
		int height = frame.rows;

		cv::Mat img, img_b, img_g, img_intersection;
		cv::cvtColor(frame, img, cv::COLOR_BGR2YUV);

		concurrency::parallel_invoke(
			[&img, &img_b, &B_range, width, height] {
				get_binary_image(img, B_range, img_b, 3);
			},
			[&img, &img_g, &G_range, width, height] {
				get_binary_image(img, G_range, img_g, 3);
			}
			);

		frame.copyTo(img);

		img.setTo(cv::Scalar(255, 0, 0), img_b);
		img.setTo(cv::Scalar(0, 255, 0), img_g);

		cv::bitwise_and(img_b, img_g, img_intersection);
		img.setTo(cv::Scalar(0, 0, 255), img_intersection);

		draw_text(QString(
			"NOTE: intersection points shown as Red and will be treated as related to green for get device position\n"
			"Press 'Enter' for use current colors as original colors. Current vs original colors:\n"
			"b[%1(%2)-%3(%4)][%5(%6)-%7(%8)][%9(%10)-%11(%12)]\n"
			"g[%13(%14)-%15(%16)][%17(%18)-%19(%20)][%21(%22)-%23(%24)]\n"
			"Press b[q/w/e/r][a/s/d/f][z/x/c/v] | g[t/y/u/i][g/h/j/k][b/n/m/,] for change colors")
			.arg(B_range[0][0])
			.arg(g_B_range[0][0])
			.arg(B_range[0][1])
			.arg(g_B_range[0][1])
			.arg(B_range[1][0])
			.arg(g_B_range[1][0])
			.arg(B_range[1][1])
			.arg(g_B_range[1][1])
			.arg(B_range[2][0])
			.arg(g_B_range[2][0])
			.arg(B_range[2][1])
			.arg(g_B_range[2][1])
			.arg(G_range[0][0])
			.arg(g_G_range[0][0])
			.arg(G_range[0][1])
			.arg(g_G_range[0][1])
			.arg(G_range[1][0])
			.arg(g_G_range[1][0])
			.arg(G_range[1][1])
			.arg(g_G_range[1][1])
			.arg(G_range[2][0])
			.arg(g_G_range[2][0])
			.arg(G_range[2][1])
			.arg(g_G_range[2][1])
			, img);
		show_frame_in_cv_window(title, img);

		int key = cv::waitKey(0);

		if ((key == 27 /* Esc key */) ||
			(cv::getWindowProperty(title, cv::WND_PROP_VISIBLE) != 1.0))
		{
			break;
		}

		else if (key == 13) // Enter key
		{
			std::copy(&B_range[0][0], &B_range[0][0] + 3 * 2, &g_B_range[0][0]);
			std::copy(&G_range[0][0], &G_range[0][0] + 3 * 2, &g_G_range[0][0]);
		}

		else if (key == 'w')
		{
			B_range[0][0] = min(B_range[0][0] + 1, 255);
		}
		else if (key == 'q')
		{
			B_range[0][0] = max(B_range[0][0] - 1, 0);
		}
		else if (key == 'r')
		{
			B_range[0][1] = min(B_range[0][1] + 1, 255);
		}
		else if (key == 'e')
		{
			B_range[0][1] = max(B_range[0][1] - 1, 0);
		}

		else if (key == 's')
		{
			B_range[1][0] = min(B_range[1][0] + 1, 255);
		}
		else if (key == 'a')
		{
			B_range[1][0] = max(B_range[1][0] - 1, 0);
		}
		else if (key == 'f')
		{
			B_range[1][1] = min(B_range[1][1] + 1, 255);
		}
		else if (key == 'd')
		{
			B_range[1][1] = max(B_range[1][1] - 1, 0);
		}

		else if (key == 'x')
		{
			B_range[2][0] = min(B_range[2][0] + 1, 255);
		}
		else if (key == 'z')
		{
			B_range[2][0] = max(B_range[2][0] - 1, 0);
		}
		else if (key == 'v')
		{
			B_range[2][1] = min(B_range[2][1] + 1, 255);
		}
		else if (key == 'c')
		{
			B_range[2][1] = max(B_range[2][1] - 1, 0);
		}

		//-----------------------

		else if (key == 'y')
		{
			G_range[0][0] = min(G_range[0][0] + 1, 255);
		}
		else if (key == 't')
		{
			G_range[0][0] = max(G_range[0][0] - 1, 0);
		}
		else if (key == 'i')
		{
			G_range[0][1] = min(G_range[0][1] + 1, 255);
		}
		else if (key == 'u')
		{
			G_range[0][1] = max(G_range[0][1] - 1, 0);
		}

		else if (key == 'h')
		{
			G_range[1][0] = min(G_range[1][0] + 1, 255);
		}
		else if (key == 'g')
		{
			G_range[1][0] = max(G_range[1][0] - 1, 0);
		}
		else if (key == 'k')
		{
			G_range[1][1] = min(G_range[1][1] + 1, 255);
		}
		else if (key == 'j')
		{
			G_range[1][1] = max(G_range[1][1] - 1, 0);
		}

		else if (key == 'n')
		{
			G_range[2][0] = min(G_range[2][0] + 1, 255);
		}
		else if (key == 'b')
		{
			G_range[2][0] = max(G_range[2][0] - 1, 0);
		}
		else if (key == ',')
		{
			G_range[2][1] = min(G_range[2][1] + 1, 255);
		}
		else if (key == 'm')
		{
			G_range[2][1] = max(G_range[2][1] - 1, 0);
		}
	}

	g_save_images = true;
}

void ThreadedCapture::start(cv::VideoCapture* p_capture, int buf_size) {
	stop();

	buf_size = (buf_size < 1) ? 1 : buf_size;
	this->buffer_size = buf_size;

	{
		std::lock_guard<std::mutex> lock(cap_mutex);
		p_cap = p_capture;
		latest_frame.release();
		m_frame_read_time.QuadPart = 0;
		msec_pos_latest_frame = 0;
		has_new_frame = false;
		frame_queue.clear();
		producer_total = 0;
		consumer_total = 0;
	}

	if (p_cap && p_cap->isOpened())
	{
		is_running = true;
		capture_thread = std::thread(&ThreadedCapture::capture_loop, this);
	}
}

void ThreadedCapture::stop() {
	is_running = false;
	if (capture_thread.joinable()) {
		capture_thread.join();
	}
}

__int64 ThreadedCapture::get_skipped_frames()
{
	std::lock_guard<std::mutex> lock(cap_mutex);
	return producer_total - consumer_total;
}

__int64 ThreadedCapture::get_bad_frames()
{
	std::lock_guard<std::mutex> lock(cap_mutex);
	return bad_total;
}

void ThreadedCapture::clean_counters()
{
	std::lock_guard<std::mutex> lock(cap_mutex);
	bad_total = 0;
	producer_total = 0;
	consumer_total = 0;
}

void ThreadedCapture::capture_loop() {
	// P-core pin (T3, see ThreadAffinity.h). On hybrid CPUs this keeps
	// the OpenCV capture loop on a high-performance core. Without this
	// the Windows scheduler can migrate this thread onto an E-core
	// mid-frame and the user observes the random 50-fps dips.
	::ThreadAffinity::pinCurrentThread(/*idx=*/2, ::ThreadAffinity::kTagThreadedCapture);

	//Legacy placeholder (kept for historical grep-ability):
	//(previously) SetThreadAffinityMask(GetCurrentThread(), 0x04);

	cv::Mat local_frame;
	__int64 msec_frame_prev_pos = -1;
	__int64 msec_frame_cur_pos;
	LARGE_INTEGER frame_read_time;

	/*LARGE_INTEGER start_time, Frequency;
	QueryPerformanceFrequency(&Frequency);*/

	while (is_running)
	{
		//QueryPerformanceCounter(&start_time);

		if (p_cap->read(local_frame) && !g_stop_run)
		{
			QueryPerformanceCounter(&frame_read_time);
			msec_frame_cur_pos = p_cap->get(cv::CAP_PROP_POS_MSEC);

			//int dt = time_diff_in_milliseconds(frame_read_time, start_time, Frequency);
			//if (dt >= 40)
			//{
			//	show_msg("capture_loop dt >= 40");
			//}

			if (msec_frame_cur_pos != msec_frame_prev_pos && !local_frame.empty())
			{
				msec_frame_prev_pos = msec_frame_cur_pos;

				if (buffer_size <= 1)
				{
					// Legacy single-slot fast path - exactly as before.
					std::lock_guard<std::mutex> lock(cap_mutex);
					producer_total++;
					std::swap(latest_frame, local_frame);
					m_frame_read_time = frame_read_time;
					msec_pos_latest_frame = msec_frame_cur_pos;
					has_new_frame = true;
					cvar.notify_one();
				}
				else
				{
					// FIFO ring buffer - consumer receives all accumulated frames in order.
					std::lock_guard<std::mutex> lock(cap_mutex);
					frame_queue.push_back(QueuedFrame{ std::move(local_frame), msec_frame_cur_pos, frame_read_time });
					while ((int)frame_queue.size() > buffer_size) { frame_queue.pop_front(); }  // drop oldest if full
					cvar.notify_one();
				}
			}
			else
			{
				std::lock_guard<std::mutex> lock(cap_mutex);
				bad_total++;
			}
		}
		else {
			std::lock_guard<std::mutex> lock(cap_mutex);
			has_new_frame = false;
			is_running = false;
			cvar.notify_all();
			break;
		}

		//std::this_thread::yield();
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
}

bool ThreadedCapture::wait_and_get_fresh_frame(cv::Mat& output_frame, __int64& msec_pos_output_frame, LARGE_INTEGER& frame_read_time) {
	if (!is_running) return false;

	if (buffer_size <= 1)
	{
		// Legacy single-slot path - exactly as before.
		std::unique_lock<std::mutex> lock(cap_mutex);
		cvar.wait(lock, [this] { return this->has_new_frame || !this->is_running; });
		if (!is_running) return false;
		std::swap(output_frame, latest_frame);
		frame_read_time = m_frame_read_time;
		msec_pos_output_frame = msec_pos_latest_frame;
		has_new_frame = false;
		consumer_total++;
		return true;
	}

	// FIFO ring-buffer path - return next queued frame (oldest first).
	std::unique_lock<std::mutex> lock(cap_mutex);
	cvar.wait(lock, [this] { return !this->frame_queue.empty() || !this->is_running; });
	if (frame_queue.empty()) return false;
	QueuedFrame q = std::move(frame_queue.front());
	frame_queue.pop_front();
	output_frame = std::move(q.frame);
	frame_read_time = q.read_time;
	msec_pos_output_frame = q.msec;
	consumer_total++;
	return true;
}

void set_webcam_fps(cv::VideoCapture& capture)
{
	if (g_webcam_fps > 0)
	{
		capture.set(cv::CAP_PROP_FPS, g_webcam_fps);
	}

	cv::Mat frame;
	capture.read(frame);

	double cur_webcam_fps = capture.get(cv::CAP_PROP_FPS);
	if (cur_webcam_fps < 10)
	{
		error_msg(QString("ERROR: got strange webcam fps:%1 from capture.get(cv::CAP_PROP_FPS) please try manually set webcam_fps in settings.xml to 30, 60, etc").arg(g_webcam_fps));
	}

	if ((g_webcam_fps > 0) && (cur_webcam_fps != g_webcam_fps))
	{
		show_msg(QString("Camera doesn't support %1 fps, and currently use %2 fps")
			.arg(g_webcam_fps)
			.arg(cur_webcam_fps),
			5000, MessageType::Always);
	}

	g_webcam_fps = cur_webcam_fps;
}

enum StandardCaptureModes {
	CAP_MODE_BGR = 0,
	CAP_MODE_RGB = 1,
	CAP_MODE_GRAY = 2,
	CAP_MODE_YUYV = 22,
	CAP_MODE_YV12 = 23,
	CAP_MODE_I420 = 24,
	CAP_MODE_NV12 = 25,
	CAP_MODE_MJPEG = 26
};

class CaptureModeUtils {
public:
	static QString to_string(int mode) {
		switch (mode) {
		case StandardCaptureModes::CAP_MODE_BGR:   return "Uncompressed BGR (Native OpenCV)";
		case StandardCaptureModes::CAP_MODE_RGB:   return "Uncompressed RGB";
		case StandardCaptureModes::CAP_MODE_GRAY:  return "Grayscale (8-bit)";
		case StandardCaptureModes::CAP_MODE_YUYV:  return "YUY2 / YUYV (Raw Uncompressed Stream)";
		case StandardCaptureModes::CAP_MODE_YV12:  return "YV12 (YUV 4:2:0 Planar)";
		case StandardCaptureModes::CAP_MODE_I420:  return "I420 / IYUV (YUV 4:2:0)";
		case StandardCaptureModes::CAP_MODE_NV12:  return "NV12 (Bi-Planar YUV 4:2:0)";
		case StandardCaptureModes::CAP_MODE_MJPEG: return "MJPEG (Motion JPEG Compressed)";
		default:                                   return QString("UNKNOWN FORMAT (%1)").arg(mode);
		}
	}
};

enum OpenCvExposureModes {
	Manual = 1,
	Auto = 2
};

void set_camera_settings(cv::VideoCapture& capture)
{
	cv::Mat frame;

	show_msg("Setting Webcam settings ...\n", 120000, MessageType::Always);

	double cur_webcam_fps = max(capture.get(cv::CAP_PROP_FPS), 10);

	/*int fourcc_yuy2 = cv::VideoWriter::fourcc('Y', 'U', 'Y', '2');
	int fourcc_mjpg = cv::VideoWriter::fourcc('M', 'J', 'P', 'G');
	int cur_fourcc = static_cast<int>(capture.get(cv::CAP_PROP_FOURCC));

	if (cur_fourcc != fourcc_yuy2 && cur_fourcc != StandardCaptureModes::CAP_MODE_YUYV)
	{
		capture.set(cv::CAP_PROP_FOURCC, fourcc_yuy2);
		cur_fourcc = static_cast<int>(capture.get(cv::CAP_PROP_FOURCC));

		if (cur_fourcc != fourcc_yuy2 && cur_fourcc != StandardCaptureModes::CAP_MODE_YUYV)
		{
			show_msg(QString("fourcc:YUY2 is not supported by Webcam\n"
				"fourcc:%1 currently is used")
				.arg(CaptureModeUtils::to_string(cur_fourcc)), 5000, MessageType::Always);
		}
	}*/

	capture.set(cv::CAP_PROP_FRAME_WIDTH, g_webcam_frame_width);
	capture.set(cv::CAP_PROP_FRAME_HEIGHT, g_webcam_frame_height);
	capture.set(cv::CAP_PROP_BUFFERSIZE, 1);

	int webcam_frame_width = capture.get(cv::CAP_PROP_FRAME_WIDTH);
	int webcam_frame_height = capture.get(cv::CAP_PROP_FRAME_HEIGHT);

	if ((webcam_frame_width != g_webcam_frame_width) || (webcam_frame_height != g_webcam_frame_height))
	{
		show_msg(QString("%1:%2 resolution is not supported by Webcam\n"
			"%3:%4 resolution is currently used by Webcam")
			.arg(g_webcam_frame_width)
			.arg(g_webcam_frame_height)
			.arg(webcam_frame_width)
			.arg(webcam_frame_height), 5000, MessageType::Always);
		g_webcam_frame_width = webcam_frame_width;
		g_webcam_frame_height = webcam_frame_height;
	}

	set_webcam_fps(capture);

	if (g_webcam_focus >= 0)
	{
		capture.set(cv::CAP_PROP_AUTOFOCUS, 0);
		capture.set(cv::CAP_PROP_FOCUS, g_webcam_focus);
	}
	else
	{
		capture.set(cv::CAP_PROP_AUTOFOCUS, 1);
	}

	if (g_webcam_exposure != 0)
	{
		capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Auto);

		for (int i = 0; i < g_webcam_fps * 2; i++)
		{
			capture.read(frame);
		}

		capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
		capture.set(cv::CAP_PROP_GAIN, 0.0);
		capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure);

		for (int i = 0; i < g_webcam_fps; i++)
		{
			capture.read(frame);
		}

		if (g_webcam_exposure < -1)
		{
			capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
			capture.set(cv::CAP_PROP_GAIN, 0.0);
			capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure + 1);

			for (int i = 0; i < g_webcam_fps; i++)
			{
				capture.read(frame);
			}

			capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
			capture.set(cv::CAP_PROP_GAIN, 0.0);
			capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure);

			for (int i = 0; i < g_webcam_fps; i++)
			{
				capture.read(frame);
			}
		}
	}
	else
	{
		capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Auto);

		for (int i = 0; i < g_webcam_fps * 2; i++)
		{
			capture.read(frame);
		}
	}
}

bool init_camera(cv::VideoCapture &capture)
{
	bool res = false;
	g_webcam_msmf_supported = false;
	cv::Mat frame;

	int video_dev_id = get_video_dev_id();
	if (video_dev_id == -1)
	{
		return false;
	}

	show_msg("", 0, MessageType::Clean);
	show_msg("Connecting to Webcam with API: CAP_MSMF ...\n", 120000, MessageType::Always);

	capture.open(video_dev_id, cv::CAP_MSMF, {cv::CAP_PROP_HW_ACCELERATION, cv::VIDEO_ACCELERATION_NONE});

	if (capture.isOpened())
	{
		/**
		 * Note on: g_high_precision_timer_guard.Start() => timeBeginPeriod(1)
		 * Microsoft Media Foundation (MSMF) internally manages the system timer resolution
		 * or leverages the Windows Multimedia Class Scheduler Service (MMCSS).
		 * When OpenCV initializes the camera using cv::CAP_MSMF, the underlying MSMF
		 * components automatically request high scheduler precision to prevent frame drops.
		 * Therefore, calling timeBeginPeriod(1) is redundant here.
		 *
		 * However, if MSMF is not supported and the system falls back to older backends
		 * like DirectShow (cv::CAP_DSHOW), timeBeginPeriod(1) must be called manually
		 * to ensure stable framerate and avoid jitter.
		 */

		set_camera_settings(capture);
		res = capture.read(frame);

		if (res)
		{
			double msec = capture.get(cv::CAP_PROP_POS_MSEC);

			if (msec <= 0.0) {
				show_msg(QString("API: CAP_MSMF is not supported by Webcam, returned CAP_PROP_POS_MSEC:%1 <= 0.0").arg(msec), 5000, MessageType::Always);
				capture.release();
				res = false;
			}
			else
			{
				g_webcam_msmf_supported = true;
			}
		}
	}
	else
	{
		show_msg("API: CAP_MSMF is not supported by Webcam, failed to start CAP_MSMF", 5000, MessageType::Always);
	}

	if (!g_webcam_msmf_supported)
	{
		show_msg("Connecting to Webcam with default API ...\n", 120000, MessageType::Always);
		capture.open(video_dev_id, cv::CAP_ANY, { cv::CAP_PROP_HW_ACCELERATION, cv::VIDEO_ACCELERATION_NONE });

		if (capture.isOpened())
		{
			g_high_precision_timer_guard.Start();
			set_camera_settings(capture);
			res = capture.read(frame);
		}
		else
		{
			error_msg("ERROR: Failed to start Webcam video capture with default API");
		}
	}

	if (res)
	{
		__int64 msec_video_cur_pos;
		LARGE_INTEGER cur_time;
		QueryPerformanceFrequency(&g_frequency);

		// getting initial g_delta_frame_read_time_vs_video_time
		g_delta_frame_read_time_vs_video_time = (std::numeric_limits<__int64>::max)();
		for (int i = 0; i < g_webcam_fps; i++)
		{
			get_new_camera_frame(capture, frame, msec_video_cur_pos);
		}

		show_msg("", 0, MessageType::Clean);

		if (msec_video_cur_pos <= 0.0) {
			g_high_precision_timer_guard.Stop();
			capture.release();
			error_msg(QString("ERROR: CAP_PROP_POS_MSEC:%1 <= 0.0").arg(msec_video_cur_pos));
			res = false;
		}
	}

	return res;
}

struct SelectionState {
	bool is_drawing = false;
	bool is_finished = false;
	cv::Point start_point;
	cv::Point end_point;
	cv::Rect selection_rect;
	bool ctrl_pressed = false;
	bool shift_pressed = false;
};

SelectionState g_selection;

void on_mouse_click(int event, int x, int y, int flags, void* userdata) {
	SelectionState* state = reinterpret_cast<SelectionState*>(userdata);

	state->ctrl_pressed = (flags & cv::EVENT_FLAG_CTRLKEY) != 0;
	state->shift_pressed = (flags & cv::EVENT_FLAG_SHIFTKEY) != 0;

	if (event == cv::EVENT_LBUTTONDOWN) {
		if (state->ctrl_pressed || state->shift_pressed) {
			state->is_drawing = true;
			state->start_point = cv::Point(x, y);
			state->end_point = cv::Point(x, y);
			state->selection_rect = cv::Rect();
		}
	}

	else if (event == cv::EVENT_MOUSEMOVE && state->is_drawing) {
		state->end_point = cv::Point(x, y);
		state->selection_rect = cv::Rect(state->start_point, state->end_point);
	}

	else if (event == cv::EVENT_LBUTTONUP && state->is_drawing) {
		state->is_drawing = false;
		state->is_finished = true;
		state->end_point = cv::Point(x, y);
		state->selection_rect = cv::Rect(state->start_point, state->end_point);
	}
}

void calculate_yuv_range(const cv::Mat& yuv_img, cv::Rect selection_rect, int(&range)[3][2])
{
	range[0][0] = 0; range[0][1] = 255; // Y
	range[1][0] = 0; range[1][1] = 255; // U
	range[2][0] = 0; range[2][1] = 255; // V

	cv::Rect safe_rect = selection_rect & cv::Rect(0, 0, yuv_img.cols, yuv_img.rows);

	cv::Mat roi = yuv_img(safe_rect);

	cv::Scalar mean, stddev;
	cv::meanStdDev(roi, mean, stddev);

	double sigma_multiplier = 2.0;

	for (int i = 0; i < 3; ++i) {
		double min_val = mean[i] - max(sigma_multiplier * stddev[i], 30);
		double max_val = mean[i] + max(sigma_multiplier * stddev[i], 30);
		range[i][0] = max(0, min_val);
		range[i][1] = min(255, max_val);
	}
}

void get_webcam_latency()
{
	g_pCapture = new cv::VideoCapture;

	if (init_camera(*g_pCapture))
	{
		g_threaded_capture.start(g_pCapture);

		FastLatencyWindow* latency_win = new FastLatencyWindow(nullptr);

		latency_win->setFocus();

		latency_win->showFullScreen();
	}
	else
	{
		delete g_pCapture;
		g_pCapture = NULL;
		error_msg("ERROR: Failed to connect to Webcam");
		return;
	}
}

void test_camera()
{
	cv::VideoCapture capture;

	if (init_camera(capture))
	{
		cv::Mat frame;
		__int64 msec_video_cur_pos;
		int B_range[3][2];
		int G_range[3][2];
		cv::String title("Test Webcam With Hismith");

		std::copy(&g_B_range[0][0], &g_B_range[0][0] + 3 * 2, &B_range[0][0]);
		std::copy(&g_G_range[0][0], &g_G_range[0][0] + 3 * 2, &G_range[0][0]);

		cv::namedWindow(title, 1);
		cv::setWindowProperty(title, cv::WND_PROP_TOPMOST, 1);
		int sw = (int)GetSystemMetrics(SM_CXSCREEN);
		int sh = (int)GetSystemMetrics(SM_CYSCREEN);
		cv::moveWindow(title, (sw - g_webcam_frame_width) / 2, (sh - g_webcam_frame_height) / 2);

		cv::setMouseCallback(title, on_mouse_click, &g_selection);

		g_threaded_capture.start(&capture);

		while (1)
		{
			get_new_camera_frame(capture, frame, msec_video_cur_pos);

			int width = frame.cols;
			int height = frame.rows;

			cv::Mat img, img_b, img_g, img_intersection;
			bool is_ctrl_held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
			bool is_shift_held = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

			if (!is_ctrl_held && !is_shift_held)
			{
				cv::cvtColor(frame, img, cv::COLOR_BGR2YUV);

				if (g_selection.is_finished)
				{
					if (g_selection.ctrl_pressed || g_selection.shift_pressed)
					{
						if (g_selection.ctrl_pressed)
						{
							calculate_yuv_range(img, g_selection.selection_rect, B_range);
						}
						else
						{
							calculate_yuv_range(img, g_selection.selection_rect, G_range);
						}
					}
					g_selection.is_finished = false;
					g_selection.ctrl_pressed = false;
					g_selection.shift_pressed = false;
				}

				concurrency::parallel_invoke(
					[&img, &img_b, &B_range, width, height] {
						get_binary_image(img, B_range, img_b, 3);
					},
					[&img, &img_g, &G_range, width, height] {
						get_binary_image(img, G_range, img_g, 3);
					}
				);

				frame.copyTo(img);

				img.setTo(cv::Scalar(255, 0, 0), img_b);
				img.setTo(cv::Scalar(0, 255, 0), img_g);

				cv::bitwise_and(img_b, img_g, img_intersection);
				img.setTo(cv::Scalar(0, 0, 255), img_intersection);
			}
			else
			{
				frame.copyTo(img);
			}

			draw_text(QString(
				"NOTE: intersection points shown as Red and will be treated as related to green for get device position\n"
				"Press 'Enter' for use current colors as original colors. Current vs original colors:\n"
				"b[%1(%2)-%3(%4)][%5(%6)-%7(%8)][%9(%10)-%11(%12)]\n"
				"g[%13(%14)-%15(%16)][%17(%18)-%19(%20)][%21(%22)-%23(%24)]\n"
				"Press b[q/w/e/r][a/s/d/f][z/x/c/v] | g[t/y/u/i][g/h/j/k][b/n/m/,] for change colors\n"
				"Or hold Ctrl or Shift with select area by left mouse button for auto detect color\n"
				"fps: %25, focus: %26 press '[' or ']' for change, exposure: %27 press '-' or '=' for change"
				)
				.arg(B_range[0][0])
				.arg(g_B_range[0][0])
				.arg(B_range[0][1])
				.arg(g_B_range[0][1])
				.arg(B_range[1][0])
				.arg(g_B_range[1][0])
				.arg(B_range[1][1])
				.arg(g_B_range[1][1])
				.arg(B_range[2][0])
				.arg(g_B_range[2][0])
				.arg(B_range[2][1])
				.arg(g_B_range[2][1])
				.arg(G_range[0][0])
				.arg(g_G_range[0][0])
				.arg(G_range[0][1])
				.arg(g_G_range[0][1])
				.arg(G_range[1][0])
				.arg(g_G_range[1][0])
				.arg(G_range[1][1])
				.arg(g_G_range[1][1])
				.arg(G_range[2][0])
				.arg(g_G_range[2][0])
				.arg(G_range[2][1])
				.arg(g_G_range[2][1])
				.arg(g_webcam_fps)
				.arg(g_webcam_focus)
				.arg(g_webcam_exposure)
				, img);

			if (g_selection.is_drawing) {
				cv::Scalar color = g_selection.ctrl_pressed ? cv::Scalar(255, 0, 0) : cv::Scalar(0, 255, 0);
				cv::rectangle(img, g_selection.selection_rect, cv::Scalar(0, 0, 0), 4, cv::LINE_AA);
				cv::rectangle(img, g_selection.selection_rect, color, 1, cv::LINE_AA);
			}

			show_frame_in_cv_window(title, img);

			int key = cv::waitKey(1);

			if ((key == 27 /* Esc key */) ||
				(cv::getWindowProperty(title, cv::WND_PROP_VISIBLE) != 1.0))
			{
				break;
			}

			else if (key == 13) // Enter key
			{
				std::copy(&B_range[0][0], &B_range[0][0] + 3 * 2, &g_B_range[0][0]);
				std::copy(&G_range[0][0], &G_range[0][0] + 3 * 2, &g_G_range[0][0]);
			}

			else if (key == 'w')
			{
				B_range[0][0] = min(B_range[0][0] + 1, 255);
			}
			else if (key == 'q')
			{
				B_range[0][0] = max(B_range[0][0] - 1, 0);
			}
			else if (key == 'r')
			{
				B_range[0][1] = min(B_range[0][1] + 1, 255);
			}
			else if (key == 'e')
			{
				B_range[0][1] = max(B_range[0][1] - 1, 0);
			}

			else if (key == 's')
			{
				B_range[1][0] = min(B_range[1][0] + 1, 255);
			}
			else if (key == 'a')
			{
				B_range[1][0] = max(B_range[1][0] - 1, 0);
			}
			else if (key == 'f')
			{
				B_range[1][1] = min(B_range[1][1] + 1, 255);
			}
			else if (key == 'd')
			{
				B_range[1][1] = max(B_range[1][1] - 1, 0);
			}

			else if (key == 'x')
			{
				B_range[2][0] = min(B_range[2][0] + 1, 255);
			}
			else if (key == 'z')
			{
				B_range[2][0] = max(B_range[2][0] - 1, 0);
			}
			else if (key == 'v')
			{
				B_range[2][1] = min(B_range[2][1] + 1, 255);
			}
			else if (key == 'c')
			{
				B_range[2][1] = max(B_range[2][1] - 1, 0);
			}

			//-----------------------

			else if (key == 'y')
			{
				G_range[0][0] = min(G_range[0][0] + 1, 255);
			}
			else if (key == 't')
			{
				G_range[0][0] = max(G_range[0][0] - 1, 0);
			}
			else if (key == 'i')
			{
				G_range[0][1] = min(G_range[0][1] + 1, 255);
			}
			else if (key == 'u')
			{
				G_range[0][1] = max(G_range[0][1] - 1, 0);
			}

			else if (key == 'h')
			{
				G_range[1][0] = min(G_range[1][0] + 1, 255);
			}
			else if (key == 'g')
			{
				G_range[1][0] = max(G_range[1][0] - 1, 0);
			}
			else if (key == 'k')
			{
				G_range[1][1] = min(G_range[1][1] + 1, 255);
			}
			else if (key == 'j')
			{
				G_range[1][1] = max(G_range[1][1] - 1, 0);
			}

			else if (key == 'n')
			{
				G_range[2][0] = min(G_range[2][0] + 1, 255);
			}
			else if (key == 'b')
			{
				G_range[2][0] = max(G_range[2][0] - 1, 0);
			}
			else if (key == ',')
			{
				G_range[2][1] = min(G_range[2][1] + 1, 255);
			}
			else if (key == 'm')
			{
				G_range[2][1] = max(G_range[2][1] - 1, 0);
			}

			//-----------------------

			else if (key == '[')
			{
				g_webcam_focus--;
				if (g_webcam_focus < -1)
				{
					g_webcam_focus = -1;
				}

				if (g_webcam_focus >= 0)
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 0);
					capture.set(cv::CAP_PROP_FOCUS, g_webcam_focus);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 1);
				}
			}
			else if (key == ']')
			{
				g_webcam_focus++;

				if (g_webcam_focus >= 0)
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 0);
					capture.set(cv::CAP_PROP_FOCUS, g_webcam_focus);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 1);
				}
			}

			//-----------------------

			else if (key == '-')
			{
				g_webcam_exposure--;

				if (g_webcam_exposure == 0)
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Auto);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
					capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure);
					capture.set(cv::CAP_PROP_GAIN, 0.0);
				}
			}
			else if (key == '=')
			{
				g_webcam_exposure++;

				if (g_webcam_exposure == 0)
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Auto);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
					capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure);
					capture.set(cv::CAP_PROP_GAIN, 0.0);
				}
			}
		}

		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();
	}
	else
	{
		show_msg("", 0, MessageType::Clean);
	}

	cv::destroyAllWindows();
}

void test_camera_with_fredorch_f21s()
{
	cv::VideoCapture capture;

	if (init_camera(capture))
	{
		cv::Mat frame;
		__int64 msec_video_cur_pos;
		int B_range[3][2];
		cv::String title("Test Webcam With Fredorch F21S");

		std::copy(&g_B_range[0][0], &g_B_range[0][0] + 3 * 2, &B_range[0][0]);

		cv::namedWindow(title, 1);
		cv::setWindowProperty(title, cv::WND_PROP_TOPMOST, 1);
		int sw = (int)GetSystemMetrics(SM_CXSCREEN);
		int sh = (int)GetSystemMetrics(SM_CYSCREEN);
		cv::moveWindow(title, (sw - g_webcam_frame_width) / 2, (sh - g_webcam_frame_height) / 2);

		cv::setMouseCallback(title, on_mouse_click, &g_selection);

		g_threaded_capture.start(&capture);

		while (1)
		{
			get_new_camera_frame(capture, frame, msec_video_cur_pos);

			int width = frame.cols;
			int height = frame.rows;

			cv::Mat img, img_b;
			bool is_ctrl_held = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;

			if (!is_ctrl_held)
			{
				cv::cvtColor(frame, img, cv::COLOR_BGR2YUV);

				if (g_selection.is_finished)
				{
					if (g_selection.ctrl_pressed || g_selection.shift_pressed)
					{
						if (g_selection.ctrl_pressed)
						{
							calculate_yuv_range(img, g_selection.selection_rect, B_range);
						}
					}
					g_selection.is_finished = false;
					g_selection.ctrl_pressed = false;
					g_selection.shift_pressed = false;
				}

				get_binary_image(img, B_range, img_b, 3);

				frame.copyTo(img);

				img.setTo(cv::Scalar(255, 0, 0), img_b);
			}
			else
			{
				frame.copyTo(img);
			}

			draw_text(QString(
				"NOTE: Press 'Enter' for use current colors as original colors. Current vs original colors:\n"
				"[%1(%2)-%3(%4)][%5(%6)-%7(%8)][%9(%10)-%11(%12)]\n"
				"Press [q/w/e/r][a/s/d/f][z/x/c/v] for change colors\n"
				"Or hold Ctrl with select area by left mouse button for auto detect color\n"
				"fps: %13, focus: %14 press '[' or ']' for change, exposure: %15 press '-' or '=' for change"
			)
				.arg(B_range[0][0])
				.arg(g_B_range[0][0])
				.arg(B_range[0][1])
				.arg(g_B_range[0][1])
				.arg(B_range[1][0])
				.arg(g_B_range[1][0])
				.arg(B_range[1][1])
				.arg(g_B_range[1][1])
				.arg(B_range[2][0])
				.arg(g_B_range[2][0])
				.arg(B_range[2][1])
				.arg(g_B_range[2][1])
				.arg(g_webcam_fps)
				.arg(g_webcam_focus)
				.arg(g_webcam_exposure)
				, img);

			if (g_selection.is_drawing && g_selection.ctrl_pressed) {
				cv::Scalar color = cv::Scalar(255, 0, 0);
				cv::rectangle(img, g_selection.selection_rect, cv::Scalar(0, 0, 0), 4, cv::LINE_AA);
				cv::rectangle(img, g_selection.selection_rect, color, 1, cv::LINE_AA);
			}

			show_frame_in_cv_window(title, img);

			int key = cv::waitKey(1);

			if ((key == 27 /* Esc key */) ||
				(cv::getWindowProperty(title, cv::WND_PROP_VISIBLE) != 1.0))
			{
				break;
			}

			else if (key == 13) // Enter key
			{
				std::copy(&B_range[0][0], &B_range[0][0] + 3 * 2, &g_B_range[0][0]);
			}

			else if (key == 'w')
			{
				B_range[0][0] = min(B_range[0][0] + 1, 255);
			}
			else if (key == 'q')
			{
				B_range[0][0] = max(B_range[0][0] - 1, 0);
			}
			else if (key == 'r')
			{
				B_range[0][1] = min(B_range[0][1] + 1, 255);
			}
			else if (key == 'e')
			{
				B_range[0][1] = max(B_range[0][1] - 1, 0);
			}

			else if (key == 's')
			{
				B_range[1][0] = min(B_range[1][0] + 1, 255);
			}
			else if (key == 'a')
			{
				B_range[1][0] = max(B_range[1][0] - 1, 0);
			}
			else if (key == 'f')
			{
				B_range[1][1] = min(B_range[1][1] + 1, 255);
			}
			else if (key == 'd')
			{
				B_range[1][1] = max(B_range[1][1] - 1, 0);
			}

			else if (key == 'x')
			{
				B_range[2][0] = min(B_range[2][0] + 1, 255);
			}
			else if (key == 'z')
			{
				B_range[2][0] = max(B_range[2][0] - 1, 0);
			}
			else if (key == 'v')
			{
				B_range[2][1] = min(B_range[2][1] + 1, 255);
			}
			else if (key == 'c')
			{
				B_range[2][1] = max(B_range[2][1] - 1, 0);
			}

			//-----------------------

			else if (key == '[')
			{
				g_webcam_focus--;
				if (g_webcam_focus < -1)
				{
					g_webcam_focus = -1;
				}

				if (g_webcam_focus >= 0)
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 0);
					capture.set(cv::CAP_PROP_FOCUS, g_webcam_focus);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 1);
				}
			}
			else if (key == ']')
			{
				g_webcam_focus++;

				if (g_webcam_focus >= 0)
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 0);
					capture.set(cv::CAP_PROP_FOCUS, g_webcam_focus);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTOFOCUS, 1);
				}
			}

			//-----------------------

			else if (key == '-')
			{
				g_webcam_exposure--;

				if (g_webcam_exposure == 0)
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Auto);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
					capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure);
					capture.set(cv::CAP_PROP_GAIN, 0.0);
				}
			}
			else if (key == '=')
			{
				g_webcam_exposure++;

				if (g_webcam_exposure == 0)
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Auto);
				}
				else
				{
					capture.set(cv::CAP_PROP_AUTO_EXPOSURE, OpenCvExposureModes::Manual);
					capture.set(cv::CAP_PROP_EXPOSURE, g_webcam_exposure);
					capture.set(cv::CAP_PROP_GAIN, 0.0);
				}
			}
		}

		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();
	}
	else
	{
		show_msg("", 0, MessageType::Clean);
	}

	cv::destroyAllWindows();
}

double rel_move_to_dpos(double rel_move)
{
	if ((rel_move < 0) || (rel_move > 100))
	{
		error_msg(QString("ERROR: rel_move_to_dpos !(rel_move < 0) || (rel_move > 100) rel_move: %1").arg(rel_move));
	}

	double a = abs(rel_move - 50.0);
	double b = 50.0;
	double dpos = (double)(std::acos(a / b) * 180.0) / M_PI;

	if (rel_move > b)
	{
		dpos = 180.0 - dpos;
	}

	return dpos;
}

bool get_modify_funscript_move_in_out_functions(std::vector<std::vector<QPair<double, double>>>& modify_funscript_move_functions, std::vector<QPair<QPair<int, int>, std::vector<QPair<std::vector<int>, std::vector<int>>>>>& modify_funscript_move_in_out_functions)
{
	bool res = false;
	modify_funscript_move_functions.clear();
	modify_funscript_move_in_out_functions.clear();

	// "[0.25:0.38|0.75:0.62],[0.25:0.12|0.75:0.87],[unchanged]"; // [fast:slow:fast],[slow:fast:slow],[unchanged]
	QStringList modify_funscript_function_move_variants = g_modify_funscript_function_move_variants.mid(1, g_modify_funscript_function_move_variants.size() - 2).split("],[");
	for (QString& modify_funscript_function_move_variant : modify_funscript_function_move_variants)
	{
		std::vector<QPair<double, double>> modify_funscript_move_function;

		if (modify_funscript_function_move_variant == QString("unchanged"))
		{
			modify_funscript_move_functions.push_back(modify_funscript_move_function);
		}
		else
		{
			QStringList modify_funscript_function_move_variant_actions = modify_funscript_function_move_variant.split("|");
			for (QString& modify_funscript_function_move_variant_action : modify_funscript_function_move_variant_actions)
			{
				QRegularExpression re_modify_funscript_function_move_variant_action("^([\\d\\.]+):([\\d\\.]+)$");
				QRegularExpressionMatch match;

				match = re_modify_funscript_function_move_variant_action.match(modify_funscript_function_move_variant_action);
				if (!match.hasMatch())
				{
					error_msg(QString("ERROR: incorrect format of modify_funscript_function_move_variant_action: %1, it should be ddt(0.0-1.0):ddpos[0.0-1.0] or 'unchanged'").arg(modify_funscript_function_move_variant_action));
					return res;
				}
				else
				{
					double ddt = match.captured(1).toDouble();
					double ddpos = match.captured(2).toDouble();

					if (!((ddt > 0) && (ddt < 1)))
					{
						error_msg(QString("ERROR: incorrect format of ddt: %1 in modify_funscript_function_move_variant_action: %2, ddt should be: (ddt > 0) && (ddt < 1)").arg(ddt).arg(modify_funscript_function_move_variant_action));
						return res;
					}

					if (!((ddpos >= 0) && (ddpos <= 1)))
					{
						error_msg(QString("ERROR: incorrect format of ddpos: %1 in modify_funscript_function_move_variant_action: %2, ddpos should be: (ddt > 0) && (ddt < 1)").arg(ddpos).arg(modify_funscript_function_move_variant_action));
						return res;
					}

					modify_funscript_move_function.push_back(QPair<double, double>(ddt, ddpos));
				}
			}

			modify_funscript_move_functions.push_back(modify_funscript_move_function);
		}
	}

	// [0-200:1/2|2/1|random/random],[200-maximum:0/0]
	QString modify_funscript_function_move_in_out_variant = g_pW->ui->functionsMoveInOutVariants->itemText(g_functions_move_in_out_variant - 1);
	QStringList modify_funscript_function_move_in_out_variants = modify_funscript_function_move_in_out_variant.mid(1, modify_funscript_function_move_in_out_variant.size() - 2).split("],[");
	for (QString& modify_funscript_function_move_in_out_sub_variant : modify_funscript_function_move_in_out_variants)
	{
		QRegularExpression re_modify_funscript_move_in_out_function("^(\\d+)\\-(\\d+|maximum):([^:]+)$");
		QRegularExpressionMatch match;

		bool sub_res = false;

		match = re_modify_funscript_move_in_out_function.match(modify_funscript_function_move_in_out_sub_variant);
		if (match.hasMatch())
		{
			QString val;
			int min_speed = match.captured(1).toInt();

			val = match.captured(2);
			int max_speed = (val == "maximum") ? -1 : val.toInt();

			if ((max_speed != -1) && (max_speed <= min_speed))
			{
				error_msg(QString("ERROR: incorrect format of max_speed: %1 in modify_funscript_function_move_in_out_sub_variant: %2, max_speed should be > min_speed").arg(max_speed).arg(modify_funscript_function_move_in_out_sub_variant));
				return res;
			}

			val = match.captured(3);

			std::vector<QPair<std::vector<int>, std::vector<int>>> variants_pairs;

			QStringList _variants = val.split("|");
			for (QString& variant_pair : _variants)
			{
				QStringList vars_in_out = variant_pair.split("/");
				std::vector<int> variants_in;
				std::vector<int> variants_out;

				if (vars_in_out.size() == 2)
				{
					auto get_variants = [&modify_funscript_move_functions, &variant_pair, &modify_funscript_function_move_in_out_sub_variant](QString variant_str, QString move_type, std::vector<int>& variants)
					{
						if (variant_str == QString("random"))
						{
							for (int variant = 0; variant < modify_funscript_move_functions.size(); variant++)
							{
								variants.push_back(variant);
							}
						}
						else
						{
							int variant = variant_str.toInt() - 1;

							if (!((variant >= 0) && (variant < modify_funscript_move_functions.size())))
							{
								error_msg(QString("ERROR: incorrect format of variant_%1: %2 in variant_pair: %3 in modify_funscript_function_move_in_out_sub_variant: %4, it should be >= 1, <= modify_funscript_move_functions.size() (%4) or 'random'").arg(move_type).arg(variant_str).arg(variant_pair).arg(modify_funscript_function_move_in_out_sub_variant).arg(modify_funscript_move_functions.size()));
								return false;
							}

							variants.push_back(variant);
						}

						return true;
					};

					res = get_variants(vars_in_out[0], "in", variants_in);
					if (!res)
					{
						return res;
					}

					res = get_variants(vars_in_out[1], "out", variants_out);
					if (!res)
					{
						return res;
					}

					variants_pairs.push_back(QPair<std::vector<int>, std::vector<int>>(variants_in, variants_out));
				}
			}

			modify_funscript_move_in_out_functions.push_back(QPair<QPair<int, int>, std::vector<QPair<std::vector<int>, std::vector<int>>>>(QPair<int, int>(min_speed, max_speed), variants_pairs));
			sub_res = true;
		}

		if (!sub_res)
		{
			error_msg(QString("ERROR: incorrect format of modify_funscript_function_move_in_out_sub_variant: %2,\nit should be :\n"\
				"[min_speed_in_rpm_1-max_speed_in_rpm_1:move_in_variant_id_1_1/move_out_variant_id_1_1|(or)move_in_variant_id_1_2/move_out_variant_id_1_2|...]\n"\
				"For example:\n" \
				"[0-200:2/3|3/2|random/random]\n"\
				"[200-maximum:1/1]").arg(modify_funscript_function_move_in_out_sub_variant));
			return res;
		}
	}

	return true;
}

bool get_parsed_funscript_data(QString funscript_fname, std::vector<QPair<int, double>>& funscript_data_maped, speeds_data &all_speeds_data, QString *p_res_details)
{
	bool res = false;

	QString result_details;
	QFile file(funscript_fname);
	if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
	{
		show_msg(QString("ERROR: Failed to open funscript file for read: %1").arg(funscript_fname));
		return res;
	}
	QTextStream in(&file);
	QString line = in.readAll();
	file.close();

	line.replace(QRegularExpression("[\\n\\r\\s]+"), "");

	QRegularExpression re_actions("\"actions\":\\[([^\\]]+)\\]");
	QRegularExpression re_at_action("at\\D*(\\d+)");
	QRegularExpression re_pos_action("pos\\D*(\\d+)");
	QRegularExpressionMatch match;

	match = re_actions.match(line);
	if (!match.hasMatch())
	{
		show_msg(QString("ERROR: actions not found in file: %1").arg(funscript_fname));
		return res;
	}

	QStringList actions = match.captured(1).split("},{");
	int at, pos;
	int size = actions.size();
	std::vector<QPair<int, double>> funscript_data(size);

	int id = 0, last_set_id_data = -1;
	for (QString& action : actions)
	{
		match = re_at_action.match(action);
		if (!match.hasMatch())
		{
			show_msg(QString("ERROR: at action data [%1] not match regex in file: %2").arg(action).arg(funscript_fname));
			return res;
		}
		at = match.captured(1).toInt();

		match = re_pos_action.match(action);
		if (!match.hasMatch())
		{
			show_msg(QString("ERROR: pos action data [%1] not match regex in file: %2").arg(action).arg(funscript_fname));
			return res;
		}
		pos = match.captured(1).toInt();

		if (!((pos >= 0) && (pos <= 100)))
		{
			show_msg(QString("ERROR: Strange pose:%1 in funscript file: %2 it should be in range 0-100").arg(pos).arg(funscript_fname));
			return res;
		}

		funscript_data[id].first = at;
		funscript_data[id].second = 100 - pos;

		id++;
	}

	int cur_move_dirrection = 0, prev_move_dirrection = 0; // 1 - move up, -1 - move down
	int prev_top_end_id = -1;
	int found_first_move;

	id = 1;
	found_first_move = 0;
	while (id < size)
	{
		if (funscript_data[id].second != funscript_data[id - 1].second)
		{
			if (!found_first_move)
			{
				found_first_move = 1;

				if (funscript_data[id].second > funscript_data[id - 1].second)
				{
					prev_move_dirrection = 1;
					prev_top_end_id = id - 1;
				}
				else
				{
					prev_move_dirrection = -1;
					prev_top_end_id = id - 1;
				}
			}
			else
			{
				if (funscript_data[id].second > funscript_data[id - 1].second)
				{
					cur_move_dirrection = 1;
				}
				else
				{
					cur_move_dirrection = -1;
				}

				if (cur_move_dirrection != prev_move_dirrection)
				{
					double min_pos, max_pos; int min_id, max_id;

					if (funscript_data[prev_top_end_id].second > funscript_data[id - 1].second)
					{
						max_pos = funscript_data[prev_top_end_id].second;
						max_id = prev_top_end_id;
						min_pos = funscript_data[id - 1].second;
						min_id = id - 1;
					}
					else
					{
						max_pos = funscript_data[id - 1].second;
						max_id = id - 1;
						min_pos = funscript_data[prev_top_end_id].second;
						min_id = prev_top_end_id;
					}

					if (max_pos - min_pos < g_min_funscript_relative_move)
					{
						int next_id, next_move_dirrection, prev_next_move_dirrection = cur_move_dirrection;

						next_id = id + 1;
						while (next_id < size)
						{
							if (funscript_data[next_id].second != funscript_data[next_id - 1].second)
							{
								if (funscript_data[next_id].second > funscript_data[next_id - 1].second)
								{
									next_move_dirrection = 1;
								}
								else
								{
									next_move_dirrection = -1;
								}

								if (next_move_dirrection != prev_next_move_dirrection)
								{
									if (funscript_data[next_id - 1].second > max_pos)
									{
										max_pos = funscript_data[next_id - 1].second;
										max_id = next_id - 1;
									}
									else if (funscript_data[next_id - 1].second < min_pos)
									{
										min_pos = funscript_data[next_id - 1].second;
										min_id = next_id - 1;
									}

									if (max_pos - min_pos >= g_min_funscript_relative_move)
									{
										break;
									}

									prev_next_move_dirrection = next_move_dirrection;
								}
							}

							next_id++;
						}

						if (result_details.size() > 0)
						{
							result_details += "\n+\n";
						}

						int id1 = prev_top_end_id;
						int id2 = max(min_id, max_id);

						if (id2 != id1)
						{
							result_details += QString("Averaged %1 positions\n").arg(id2 - id1);

							double total_move = 0.0;
							std::vector<double> i_move(id2 - id1);
							for (int i = id1 + 1; i <= id2; i++)
							{
								total_move += abs(funscript_data[i].second - funscript_data[i - 1].second);
								i_move[i - (id1 + 1)] = total_move;
							}
							double rel_move = funscript_data[id2].second - funscript_data[id1].second;

							if (total_move == 0)
							{
								show_msg(QString("ERROR: got total_move == 0 after time: %1 in file: %2").arg(funscript_data[id1].first).arg(funscript_fname));
								return res;
							}

							for (int i = id1; i <= id2; i++)
							{
								result_details += QString("%1").arg(100 - funscript_data[i].second);
								if (i < id2)
								{
									result_details += " | ";
								}
							}

							result_details += QString("\n%1 | ").arg(100 - funscript_data[id1].second);
							for (int i = id1 + 1; i <= id2; i++)
							{
								double res_inv_pos = funscript_data[id1].second + ((i_move[i - (id1 + 1)] * rel_move) / total_move);
								result_details += QString("%1").arg(100 - res_inv_pos);
								if (i < id2)
								{
									result_details += " | ";
								}
							}

							result_details += QString("\n[at:%1(%2)][pos:%3] | ").arg(funscript_data[id1].first).arg(VideoTimeToStr(funscript_data[id1].first).c_str()).arg(100 - funscript_data[id1].second);
							for (int i = id1 + 1; i <= id2; i++)
							{
								int res_inv_pos = funscript_data[id1].second + ((i_move[i - (id1 + 1)] * rel_move) / total_move);

								if ((res_inv_pos > 100) || (res_inv_pos < 0))
								{
									show_msg("ERROR: unexpected case (res_inv_pos > 100) || (res_inv_pos < 0)");
									return res;
								}

								result_details += QString("[at:%1(%2)][pos:%3][res_pos:%4]").arg(funscript_data[i].first).arg(VideoTimeToStr(funscript_data[i].first).c_str()).arg(100 - funscript_data[i].second).arg(100 - res_inv_pos);
								if (i < id2)
								{
									result_details += " | ";
								}

								funscript_data[i].second = res_inv_pos;
							}
						}

						if (next_id == size)
						{
							break;
						}
						else
						{
							id = 0;
							found_first_move = 0;
						}
					}
					else
					{
						prev_move_dirrection = cur_move_dirrection;
						prev_top_end_id = id - 1;
					}
				}
			}
		}

		id++;
	}



	if (g_modify_funscript)
	{
		std::srand(std::time(nullptr)); // use current time as seed for random generator

		std::vector<std::vector<QPair<double, double>>> modify_funscript_move_functions;
		std::vector<QPair<QPair<int, int>, std::vector<QPair<std::vector<int>, std::vector<int>>>>> modify_funscript_move_in_out_functions;
		res = get_modify_funscript_move_in_out_functions(modify_funscript_move_functions, modify_funscript_move_in_out_functions);

		if (!res)
		{
			return res;
		}

		std::list<QPair<int, double>> funscript_data_list;
		int prev_move_in_out_id = -1;
		int prev_variants_pair_id = -1;

		id = 1;
		found_first_move = 0;
		while (id < size)
		{
			if (funscript_data[id].second != funscript_data[id - 1].second)
			{
				if (!found_first_move)
				{
					found_first_move = 1;

					if (funscript_data[id].second > funscript_data[id - 1].second)
					{
						prev_move_dirrection = 1;
						prev_top_end_id = id - 1;
					}
					else
					{
						prev_move_dirrection = -1;
						prev_top_end_id = id - 1;
					}

					funscript_data_list.push_back(funscript_data[id - 1]);
				}
				else
				{
					if (funscript_data[id].second > funscript_data[id - 1].second)
					{
						cur_move_dirrection = 1;
					}
					else
					{
						cur_move_dirrection = -1;
					}

					if (cur_move_dirrection != prev_move_dirrection)
					{
						double min_pos, max_pos; int min_id, max_id;
						int move_in_out_id = -1;
						int variants_pair_id = -1;

						if (funscript_data[prev_top_end_id].second > funscript_data[id - 1].second)
						{
							max_pos = funscript_data[prev_top_end_id].second;
							max_id = prev_top_end_id;
							min_pos = funscript_data[id - 1].second;
							min_id = id - 1;
						}
						else
						{
							max_pos = funscript_data[id - 1].second;
							max_id = id - 1;
							min_pos = funscript_data[prev_top_end_id].second;
							min_id = prev_top_end_id;
						}

						if (prev_top_end_id == id - 2)
						{
							double dpos = 180.0;
							int dt = funscript_data[id - 1].first - funscript_data[prev_top_end_id].first;

							if (dt == 0)
							{
								show_msg(QString("ERROR: got dt == 0 after time: %1 in file: %2").arg(funscript_data[prev_top_end_id].first).arg(funscript_fname));
								return res;
							}

							int avg_cur_speed_in_rpm = (dpos * 1000 * 60) / (dt * 360);

							move_in_out_id = 0;
							while (move_in_out_id < modify_funscript_move_in_out_functions.size())
							{
								if ((avg_cur_speed_in_rpm >= modify_funscript_move_in_out_functions[move_in_out_id].first.first) &&
									((modify_funscript_move_in_out_functions[move_in_out_id].first.second == -1) ? true : (avg_cur_speed_in_rpm <= modify_funscript_move_in_out_functions[move_in_out_id].first.second)))
								{

									int variants_pairs_size = modify_funscript_move_in_out_functions[move_in_out_id].second.size();

									if (prev_move_dirrection == 1) // move in
									{
										variants_pair_id = (variants_pairs_size == 1) ? 0 : (std::rand() % variants_pairs_size);
									}
									else
									{
										if ((prev_move_in_out_id == move_in_out_id) && (prev_variants_pair_id != -1))
										{
											variants_pair_id = prev_variants_pair_id;
										}
										else
										{
											variants_pair_id = (variants_pairs_size == 1) ? 0 : (std::rand() % variants_pairs_size);
										}
									}

									std::vector<int>& variats_by_cur_move_type = (prev_move_dirrection == 1) ? modify_funscript_move_in_out_functions[move_in_out_id].second[variants_pair_id].first : modify_funscript_move_in_out_functions[move_in_out_id].second[variants_pair_id].second;
									int variats_by_cur_move_type_size = variats_by_cur_move_type.size();
									int variant_id = (variats_by_cur_move_type_size == 1) ? variats_by_cur_move_type[0] : variats_by_cur_move_type[std::rand() % variats_by_cur_move_type_size];

									double total_move = funscript_data[id - 1].second - funscript_data[prev_top_end_id].second;
									std::vector<QPair<double, double>>& modify_funscript_move_function = modify_funscript_move_functions[variant_id];

									int ddt, ddmove, ddt_prev = 0;

									for (QPair<double, double>& pair : modify_funscript_move_function)
									{
										ddt = (int)((double)dt * pair.first);
										ddmove = (int)((double)total_move * pair.second);

										if ((ddt > ddt_prev) && (ddt < dt))
										{
											funscript_data_list.push_back(QPair<double, double>(funscript_data[prev_top_end_id].first + ddt, funscript_data[prev_top_end_id].second + ddmove));
										}

										ddt_prev = ddt;
									}

									break;
								}

								move_in_out_id++;
							}

							funscript_data_list.push_back(funscript_data[id - 1]);
						}
						else
						{
							funscript_data_list.push_back(funscript_data[id - 1]);
						}

						prev_move_in_out_id = move_in_out_id;
						prev_variants_pair_id = variants_pair_id;
						prev_move_dirrection = cur_move_dirrection;
						prev_top_end_id = id - 1;
					}
					else
					{
						funscript_data_list.push_back(funscript_data[id - 1]);
					}
				}
			}
			else
			{
				funscript_data_list.push_back(funscript_data[id - 1]);
			}

			id++;
		}

		funscript_data_list.push_back(funscript_data[id - 1]);

		size = funscript_data_list.size();
		funscript_data.clear();
		funscript_data.reserve(size);
		std::copy(std::begin(funscript_data_list), std::end(funscript_data_list), std::back_inserter(funscript_data));
	}

	funscript_data_maped.resize(size);

	id = 1;
	found_first_move = 0;
	while (id < size)
	{
		if (funscript_data[id].second != funscript_data[id - 1].second)
		{
			if (!found_first_move)
			{
				found_first_move = 1;

				if (funscript_data[id].second > funscript_data[id - 1].second)
				{
					for (int i = 0; i <= id - 1; i++)
					{
						funscript_data_maped[i].first = funscript_data[i].first;
						funscript_data_maped[i].second = 0;
					}

					last_set_id_data = id - 1;
					prev_move_dirrection = 1;
					prev_top_end_id = id - 1;
				}
				else
				{
					for (int i = 0; i <= id - 1; i++)
					{
						funscript_data_maped[i].first = funscript_data[i].first;
						funscript_data_maped[i].second = 180;
					}

					last_set_id_data = id - 1;
					prev_move_dirrection = -1;
					prev_top_end_id = id - 1;
				}
			}
			else
			{
				if (funscript_data[id].second > funscript_data[id - 1].second)
				{
					cur_move_dirrection = 1;
				}
				else
				{
					cur_move_dirrection = -1;
				}

				if (cur_move_dirrection != prev_move_dirrection)
				{
					double min_pos, max_pos; int min_id, max_id;

					if (funscript_data[prev_top_end_id].second > funscript_data[id - 1].second)
					{
						max_pos = funscript_data[prev_top_end_id].second;
						max_id = prev_top_end_id;
						min_pos = funscript_data[id - 1].second;
						min_id = id - 1;
					}
					else
					{
						max_pos = funscript_data[id - 1].second;
						max_id = id - 1;
						min_pos = funscript_data[prev_top_end_id].second;
						min_id = prev_top_end_id;
					}

					if (max_pos - min_pos == 0)
					{
						show_msg(QString("ERROR: got max_pos - min_pos == 0 after time: %1 in file: %2").arg(funscript_data[prev_top_end_id].first).arg(funscript_fname));
						return res;
					}

					if (prev_move_dirrection == -1)
					{
						for (int i = prev_top_end_id + 1; i <= id - 1; i++)
						{
							double rel_move = ((double)(max_pos - funscript_data[i].second) * 100.0) / (double)(max_pos - min_pos);
							double dpos = rel_move_to_dpos(rel_move);
							funscript_data_maped[i].first = funscript_data[i].first;
							funscript_data_maped[i].second = funscript_data_maped[prev_top_end_id].second + dpos;
						}

						last_set_id_data = id - 1;
						prev_move_dirrection = cur_move_dirrection;
						prev_top_end_id = id - 1;
					}
					else
					{
						for (int i = prev_top_end_id + 1; i <= id - 1; i++)
						{
							double rel_move = ((double)(funscript_data[i].second - min_pos) * 100.0) / (double)(max_pos - min_pos);
							double dpos = rel_move_to_dpos(rel_move);
							funscript_data_maped[i].first = funscript_data[i].first;
							funscript_data_maped[i].second = funscript_data_maped[prev_top_end_id].second + dpos;
						}

						last_set_id_data = id - 1;
						prev_move_dirrection = cur_move_dirrection;
						prev_top_end_id = id - 1;
					}
				}
			}
		}

		id++;
	}

	if (last_set_id_data < size - 1)
	{
		id = size - 1;
		if (cur_move_dirrection == -1)
		{
			double max_pos = funscript_data[prev_top_end_id].second;
			double min_pos = funscript_data[id].second;

			if (max_pos - min_pos == 0)
			{
				show_msg(QString("ERROR: got max_pos - min_pos == 0 after time: %1 in file: %2").arg(funscript_data[prev_top_end_id].first).arg(funscript_fname));
				return res;
			}

			for (int i = prev_top_end_id + 1; i <= id; i++)
			{
				double rel_move = ((double)(max_pos - funscript_data[i].second) * 100.0) / (double)(max_pos - min_pos);
				double dpos = rel_move_to_dpos(rel_move);
				funscript_data_maped[i].first = funscript_data[i].first;
				funscript_data_maped[i].second = funscript_data_maped[prev_top_end_id].second + dpos;
			}
		}
		else
		{
			double max_pos = funscript_data[id].second;
			double min_pos = funscript_data[prev_top_end_id].second;

			if (max_pos - min_pos == 0)
			{
				show_msg(QString("ERROR: got max_pos - min_pos == 0 after time: %1 in file: %2").arg(funscript_data[prev_top_end_id].first).arg(funscript_fname));
				return res;
			}

			for (int i = prev_top_end_id + 1; i <= id; i++)
			{
				double rel_move = ((double)(funscript_data[i].second - min_pos) * 100.0) / (double)(max_pos - min_pos);
				double dpos = rel_move_to_dpos(rel_move);
				funscript_data_maped[i].first = funscript_data[i].first;
				funscript_data_maped[i].second = funscript_data_maped[prev_top_end_id].second + dpos;
			}
		}
	}

	QString cur_time_str = get_cur_time_str();

	if (p_res_details)
	{
		*p_res_details = result_details;
	}

	bool save_res_funscript = g_modify_funscript ? true : false;

	if (result_details.size() > 0)
	{
		save_res_funscript = true;

		save_text_to_file(g_root_dir + "\\res_data\\!results_for_get_parsed_funscript_data.txt",
			cur_time_str + "\nFile path: " + funscript_fname + "\n----------\n" + result_details + "\n----------\n\n",
			QFile::WriteOnly | QFile::Append | QFile::Text);
	}
	else
	{
		save_text_to_file(g_root_dir + "\\res_data\\!results_for_get_parsed_funscript_data.txt",
			cur_time_str + "\nFile path: " + funscript_fname + "\n----------\nLoaded successfully without changes\n----------\n\n",
			QFile::WriteOnly | QFile::Append | QFile::Text);
	}

	if (save_res_funscript)
	{
		QString result_funscript = "{\"actions\":[";
		for (id = 0; id < size; id++)
		{
			result_funscript += QString("{\"at\":%1,\"pos\":%2}").arg(funscript_data[id].first).arg(100 - funscript_data[id].second);
			if (id < size - 1)
			{
				result_funscript += ",";
			}
		}
		result_funscript += "]}";

		QFileInfo info(funscript_fname);
		QString fname = info.fileName();

		save_text_to_file(g_root_dir + "\\res_data\\" + fname, result_funscript, QFile::WriteOnly | QFile::Text);
	}

	res = true;
	return res;
}

// Raw funscript parser for the Fredorch F21S workflow.
// Unlike get_parsed_funscript_data() it does NOT apply the
// "Min Funscript Relative Move" / "Modify Funscript Functions" post-processing
// and returns the actions as-is with the inverted scale:
// .second = 100 - pos (0..100):
// .second == 0   -> home position (fully retracted) -> device pos == 0
// .second == 100 -> max extension (fully extended)  -> device pos == g_max_device_pos
bool get_fredorch_funscript_data(QString funscript_fname, fredorch_funscript_data& ffd, QString* p_res_details)
{
	bool res = false;
	ffd.funscript_data.clear();
	ffd.strokes_info.clear();

	QFile file(funscript_fname);
	if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
	{
		show_msg(QString("ERROR: Failed to open funscript file for read: %1").arg(funscript_fname), 5000, MessageType::Always);
		return res;
	}
	QTextStream in(&file);
	QString line = in.readAll();
	file.close();

	line.replace(QRegularExpression("[\\n\\r\\s]+"), "");

	QRegularExpression re_actions("\"actions\":\\[([^\\]]+)\\]");
	QRegularExpression re_at_action("at\\D*(\\d+)");
	QRegularExpression re_pos_action("pos\\D*(\\d+)");
	QRegularExpressionMatch match;

	match = re_actions.match(line);
	if (!match.hasMatch())
	{
		show_msg(QString("ERROR: actions not found in file: %1").arg(funscript_fname), 5000, MessageType::Always);
		return res;
	}

	QStringList actions = match.captured(1).split("},{");
	int at, pos;
	int size = actions.size();

	for (QString& action : actions)
	{
		match = re_at_action.match(action);
		if (!match.hasMatch())
		{
			show_msg(QString("ERROR: at action data [%1] not match regex in file: %2").arg(action).arg(funscript_fname), 5000, MessageType::Always);
			return res;
		}
		at = match.captured(1).toInt();

		match = re_pos_action.match(action);
		if (!match.hasMatch())
		{
			show_msg(QString("ERROR: pos action data [%1] not match regex in file: %2").arg(action).arg(funscript_fname), 5000, MessageType::Always);
			return res;
		}
		pos = match.captured(1).toInt();

		if (!((pos >= 0) && (pos <= 100)))
		{
			show_msg(QString("ERROR: Strange pose:%1 in funscript file: %2 it should be in range 0-100").arg(pos).arg(funscript_fname), 5000, MessageType::Always);
			return res;
		}

		ffd.funscript_data.push_back(QPair<int, double>(at, 100 - pos));
	}

	CurDirection dir = unknown;
	int start_id = 0;
	int idStrokeEnd = 0;
	int id = start_id + 1;
	double prevSecond = ffd.funscript_data[start_id].second;
	double strokeEndSecond = ffd.funscript_data[start_id].second;
	int idStrokeBegin = 0;

	while (id < size)
	{
		double s = ffd.funscript_data[id].second;
		CurDirection d = (s > prevSecond + 1e-6) ? forward : ((s < prevSecond - 1e-6) ? backward : unknown);
		prevSecond = s;

		if (d == unknown)
		{
			id++;
			continue;
		}

		if (dir == unknown)
		{
			dir = d;
			strokeEndSecond = s;
			idStrokeEnd = id;
		}
		else if (d == dir)
		{
			strokeEndSecond = s;
			idStrokeEnd = id;
		}
		else
		{
			while (id < size - 1 && (std::abs(s - strokeEndSecond) <= 2))
			{
				id++;
				s = ffd.funscript_data[id].second;
				d = (s > prevSecond + 1e-6) ? forward : ((s < prevSecond - 1e-6) ? backward : unknown);
				prevSecond = s;
			}

			if (d == dir)
			{
				strokeEndSecond = s;
				idStrokeEnd = id;
				id++;
				continue;
			}

			if (idStrokeEnd + 1 < id)
			{
				if (ffd.funscript_data[id - 1].first - ffd.funscript_data[idStrokeEnd].first <= 200)
				{
					ffd.funscript_data[idStrokeEnd].first = (ffd.funscript_data[idStrokeEnd].first + ffd.funscript_data[id - 1].first) / 2;
					ffd.funscript_data.erase(ffd.funscript_data.begin() + idStrokeEnd + 1, ffd.funscript_data.begin() + id);
					id = idStrokeEnd + 1;
					size = (int)ffd.funscript_data.size();
				}
			}

			ffd.strokes_info.push_back({ idStrokeBegin, idStrokeEnd, dir });
			idStrokeBegin = idStrokeEnd;

			dir = d;
			strokeEndSecond = s;
			idStrokeEnd = id;
		}

		id++;
	}
	ffd.strokes_info.push_back({ idStrokeBegin, size - 1, dir });

	res = true;
	return res;
}

bool make_move_to_with_fredorch_move_steps_info(std::vector<fredorch_move_steps_info>& fmsi, fredorch_slots_info& fsi, QString *p_add_info)
{
	for (auto& v : fmsi)
	{
		if (!g_pW->fredorch_moveTo(v.start_slot_id, v.steps, p_add_info))
		{
			show_msg("fredorch_moveTo(..) failed", 5000, MessageType::Always);
			return false;
		}

		for (int i = 0; i < v.steps.size(); i++)
		{
			if (v.steps[i] == FredorchF21sController::FREDORCH_EMPTY_SLOT)
			{
				fsi.slot_is_used[v.start_slot_id + i] = false;
			}
			else
			{
				fsi.slot_is_used[v.start_slot_id + i] = true;
			}
		}
	}

	return true;
}

bool get_clean_fredorch_move_steps_info(fredorch_slots_info& fsi, fredorch_move_steps_info& csi, int i_min, int i_max) {
	bool clean_end_found = false;
	for (int i = i_min; i <= i_max; i++)
	{
		if (fsi.slot_is_used[i])
		{
			if (clean_end_found)
			{
				show_msg(QString("clean_end_found but fsi.slot_is_used[i:%1] == true").arg(i), 5000, MessageType::Always);
				return false;
			}
			if (csi.start_slot_id == -1)
			{
				csi.start_slot_id = i;
			}
			csi.steps.emplace_back(FredorchF21sController::FREDORCH_EMPTY_SLOT);
		}
		else if (csi.start_slot_id != -1)
		{
			clean_end_found = true;
		}
	}
	return true;
}

bool get_fredorch_clean_steps_info_befor_hold_zone(fredorch_slots_info& fsi, std::vector<fredorch_move_steps_info>& fmsi)
{
	fmsi.clear();
	int next_slot_id;
	fredorch_move_steps_info clean_steps_info;

	if (fsi.cur_slot_id == 0)
	{
		next_slot_id = 5;
	}
	else if (fsi.cur_slot_id == 5)
	{
		next_slot_id = 0;
	}
	else
	{
		show_msg(QString("fsi.cur_slot_id:%1 != 0 or 5").arg(fsi.cur_slot_id), 5000, MessageType::Always);
		return false;
	}

	if (!get_clean_fredorch_move_steps_info(fsi, clean_steps_info, next_slot_id, min(next_slot_id + 5, 10) - 1))
	{
		return false;
	}

	if (clean_steps_info.start_slot_id != -1)
	{
		fmsi.push_back(clean_steps_info);
	}

	return true;
}

// reserved slots structure: 1 move 0-4 slots | 2 move 5-9 slots
bool get_fredorch_move_steps_info(std::vector<fredorch_splined_data>& fsd,
	fredorch_slots_info& fsi, std::vector<fredorch_move_steps_info>& fmsi, bool begin_from_same_slot = false)
{
	fredorch_move_steps_info cur_steps_info, clean_steps_info;
	std::vector<fredorch_splined_data> fsd_copy = fsd;

	fmsi.clear();

	if (fsd_copy.size() % 2 != 0)
	{
		fsd_copy.push_back(fsd_copy.back());
	}

	if (fsd_copy.size() > 10 || fsd_copy.size() == 0)
	{
		show_msg(QString("ERROR: fsd_copy.size():%1 : fsd_copy.size() > 10 || fsd_copy.size() == 0")
			.arg(fsd_copy.size()), 5000, MessageType::Always);
		return false;
	}

	if (fsi.cur_slot_id == -1)
	{
		fsi.cur_slot_id = 0;

		cur_steps_info.start_slot_id = 0;
		for (int i = 0; i < fsd_copy.size(); i += 2)
		{
			cur_steps_info.steps.emplace_back(fsd_copy[i].device_pos, fsd_copy[i].device_speed, fsd_copy[i + 1].device_pos, fsd_copy[i + 1].device_speed);
		}

		for (int i = fsi.cur_slot_id + cur_steps_info.steps.size(); i < 10; i++)
		{
			cur_steps_info.steps.emplace_back(FredorchF21sController::FREDORCH_EMPTY_SLOT);
		}
	}
	else
	{
		if (!begin_from_same_slot)
		{
			if (fsi.cur_slot_id == 0)
			{
				fsi.cur_slot_id = 5;
			}
			else if (fsi.cur_slot_id == 5)
			{
				fsi.cur_slot_id = 0;
			}
			else
			{
				show_msg(QString("ERROR: fsi.cur_slot_id:%1 != 0 or 5").arg(fsi.cur_slot_id), 5000, MessageType::Always);
				return false;
			}
		}

		cur_steps_info.start_slot_id = fsi.cur_slot_id;
		for (int i = 0; i < fsd_copy.size(); i += 2)
		{
			cur_steps_info.steps.emplace_back(fsd_copy[i].device_pos, fsd_copy[i].device_speed, fsd_copy[i + 1].device_pos, fsd_copy[i + 1].device_speed);
		}
		if (!get_clean_fredorch_move_steps_info(fsi, clean_steps_info, fsi.cur_slot_id + cur_steps_info.steps.size(), min(fsi.cur_slot_id + 5, 10) - 1))
		{
			return false;
		}
	}

	fmsi.push_back(cur_steps_info);

	if (clean_steps_info.start_slot_id != -1)
	{
		fmsi.push_back(clean_steps_info);
	}

	return true;
}

int get_hold_zone_spline_id(std::vector<fredorch_splined_data>& funscript_data_splined, int cur_spline_id)
{
	int res = -1;
	for (int i = cur_spline_id; i < funscript_data_splined.size(); i++)
	{
		if (funscript_data_splined[i].device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
		{
			res = i;
			break;
		}
	}
	return res;
}

void get_sub_splined_data(std::vector<fredorch_splined_data>& funscript_data_splined, int start_spline_id, std::vector<fredorch_splined_data>& sub_splined_data)
{
	sub_splined_data.clear();

	for (int i = start_spline_id; i < funscript_data_splined.size(); i++)
	{
		if (funscript_data_splined[i].device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED)
		{
			sub_splined_data.push_back(funscript_data_splined[i]);
		}
		else
		{
			break;
		}
	}
}

// Generates a discrete device-position / device-speed "spline" that
// approximates the raw funscript trajectory from action `start_id` onward
// (either to the end, or for a limited number of movements).
//
// set_time (ms) is the new start time of the first stroke. The first stroke
// (from start_id to its pre-computed stroke_end_id) is stretched / compressed
// in time so that it begins exactly at set_time while its end time stays fixed.
//
// The DP planner (FredorchSplinePlanner::planHalfStrokeDP) is invoked once
// per direction segment (half-stroke). Position mapping goes through the
// real mm calibration (fd.positions_data), so the funscript position is
// treated as a real percentage of the device travel.
//
// Planning is two-phased per stroke:
//   Phase 1 — a single DP call with the maximum possible segment count
//     (max_device_pos / 10) and min_plateau_duration = 200 ms, so the DP
//     has room to insert hold (full stop) sections (dev_speed ==
//     FredorchSplinePlanner::DEVICE_STOP_SPEED). If any hold segments are
//     produced, this plan is final and is emitted (stop entries are
//     included with device_speed == DEVICE_STOP_SPEED).
//   Phase 2 — if phase 1 produced no hold sections, the original retry loop
//     is run with the user-configured segment count (time-deviation fallback).
//
// num_movements: number of half-strokes (direction segments) to generate;
// 0 means generate to the end of the origin data.
//
// Output entries: (device_pos, device_speed, expected_time_to_action_end).
// expected_time_to_action_end accumulates the real device segment times, so
// it may drift slightly from the origin video timecodes (quantization).

bool generate_fredorch_splined_funscript(const fredorch_funscript_data& ffd, int start_id, int set_time, int set_device_pos, int end_id,
	const fredorch_data& fd, int max_device_pos, int num_movements, int max_segments, int max_segments_between_plateaus, int min_move_duration_near_plateau_ms,
	int min_plateau_ms, int min_stroke_duration_ms, int max_hold_zone_epsilon,
	int min_segment_duration_forward_ms, int min_segment_duration_backward_ms,
	std::vector<fredorch_splined_data>& funscript_data_splined, QString* p_res_details)
{
	bool res = false;
	funscript_data_splined.clear();

	// Clamp the hold-zone detection epsilon to a sane range.
	if (max_hold_zone_epsilon < 0) max_hold_zone_epsilon = 0;
	if (max_hold_zone_epsilon > 100) max_hold_zone_epsilon = 100;

	int strokeIdOffsetFromOrigin = 0;
	int strokeStartId;
	std::vector<QPair<int, double>> origin;
	std::vector<fredorch_stroke_info> strokes_info;

	auto get_str_for_time = [](int time_in_ms) {
		return QString("%1(%2)")
			.arg(time_in_ms)
			.arg(VideoTimeToStr(time_in_ms).c_str());
	};

	if (p_res_details)
	{
		*p_res_details +=
			QString("generate_fredorch_splined_funscript: "
				"start_id:%1 set_time:%2 set_device_pos:%3 end_id:%4 max_device_pos:%5 num_movements:%6 "
				"max_segments:%7 max_segments_between_plateaus:%8 min_move_duration_near_plateau_ms:%9 "
				"min_plateau_ms:%10 min_stroke_duration_ms:%11 max_hold_zone_epsilon:%12 "
				"min_segment_duration_forward_ms:%13 min_segment_duration_backward_ms:%14\n")
			.arg(start_id)
			.arg(get_str_for_time(set_time))
			.arg(set_device_pos)
			.arg(end_id)
			.arg(max_device_pos)
			.arg(num_movements)
			.arg(max_segments)
			.arg(max_segments_between_plateaus)
			.arg(min_move_duration_near_plateau_ms)
			.arg(min_plateau_ms)
			.arg(min_stroke_duration_ms)
			.arg(max_hold_zone_epsilon)
			.arg(min_segment_duration_forward_ms)
			.arg(min_segment_duration_backward_ms);
	}

	if (num_movements == 1)
	{
		for (int id=0; id < ffd.strokes_info.size(); id++)
		{
			if (ffd.strokes_info[id].stroke_end_id > start_id) { strokeIdOffsetFromOrigin = id; break; }
		}
		origin.assign(ffd.funscript_data.begin() + start_id, ffd.funscript_data.begin() + end_id + 1);
		strokes_info.emplace_back(0, end_id - start_id, (origin.back().second - origin.front().second) > 0 ? CurDirection::forward : CurDirection::backward);
		strokeStartId = 0;
	}
	else
	{
		strokeIdOffsetFromOrigin = 0;
		origin = ffd.funscript_data;
		strokes_info = strokes_info;
		strokeStartId = start_id;
	}

	int size = (int)origin.size();
	if (size == 0)
	{
		if (p_res_details)
		{
			*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: origin funscript data is empty, cannot generate splined funscript\n");
		}
		return res;
	}
	if (fd.positions_data.empty() || fd.speeds_data.empty())
	{
		if (p_res_details)
		{
			*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: fredorch statistics data is empty, cannot generate splined funscript\n");
		}
		return res;
	}

	const auto& posData = fd.positions_data;
	const auto& spdData = fd.speeds_data;

	// Locate the end of the first stroke that starts at (or after) strokeStartId.
	if (strokes_info.empty())
	{
		if (p_res_details)
		{
			*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: stroke_end_ids is empty, cannot generate splined funscript\n");
		}
		return res;
	}
	int strokeEndId = -1;
	for (const auto& s : strokes_info)
	{
		if (s.stroke_end_id > strokeStartId) { strokeEndId = s.stroke_end_id; break; }
	}
	if (strokeEndId < strokeStartId)
	{
		if (p_res_details)
		{
			*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: no stroke end id >= strokeStartId %1 found in stroke_end_ids\n").arg(strokeStartId);
		}
		return res;
	}

	int setT = set_time;

	// Plan one DP half-stroke per pre-computed stroke segment
	int movements = 0; // completed half-strokes

	auto planStroke = [&](int si) -> bool
	{
		int strokeStartTime = setT;
		int origStartTime = origin[strokeStartId].first;
		double origStrokeEndSecond = origin[strokeEndId].second;
		int strokeEndTime = origin[strokeEndId].first;

		int maxDev = max_device_pos;

		if (set_device_pos >= 0 && setT == set_time)
		{
			maxDev = max(set_device_pos, max_device_pos);
		}

		// Compute the device position that would be derived from the origin
		// data, and the target end position. These are needed to validate
		// set_device_pos before using it.
		const int computedStartDev = FredorchSplinePlanner::devPosForSecond(posData, origin[strokeStartId].second, maxDev);
		int targetDev = FredorchSplinePlanner::devPosForSecond(posData, origStrokeEndSecond, maxDev);

		// Determine whether set_device_pos is valid and should override curDev.
		// Conditions:
		//   1. set_device_pos >= 0 (explicitly provided)
		//   2. Snapped to grid, it must not equal targetDev (otherwise no movement)
		//   3. Direction must not change: if original stroke is forward (start < end),
		//      set_device_pos must still be < targetDev; if backward, set_device_pos > targetDev.
		int curDev = computedStartDev;
		bool yRescaleNeeded = false;
		if (set_device_pos >= 0 && setT == set_time)
		{
			if (set_device_pos == targetDev)
			{
				if (p_res_details)
				{
					*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: set_device_pos %1 which equals targetDev — no movement possible\n")
						.arg(set_device_pos);
				}
				return res;
			}
			const bool origForward = (origin[strokeStartId].second < origStrokeEndSecond);
			const bool setForward = (set_device_pos < targetDev);
			if (origForward != setForward)
			{
				if (p_res_details)
				{
					*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: set_device_pos %1 changes stroke direction (origForward:%2, setForward:%3, set_device_pos:%4, targetDev:%5)\n")
						.arg(set_device_pos).arg(origForward).arg(setForward).arg(set_device_pos).arg(targetDev);
				}
				return res;
			}
			curDev = set_device_pos;
			yRescaleNeeded = (set_device_pos != computedStartDev);
		}

		// -----------------------------------------------------------------
		// Reachability check: verify the device can travel from curDev to
		// targetDev at maximum speed within the available stroke duration.
		// If not, clamp targetDev to the furthest reachable position and
		// flag Y-axis rescaling.
		// -----------------------------------------------------------------
		{
			const double maxSpeedMmS = spdData.back().second; // maximum speed in mm/s
			const double distMm = std::abs(
				FredorchSplinePlanner::mmForDevPos(posData, (double)targetDev) -
				FredorchSplinePlanner::mmForDevPos(posData, (double)curDev));
			const double direction = (targetDev > curDev) ? 1.0 : -1.0;
			const double availableTimeS = (strokeEndTime - setT +
				((direction == 1.0) ? g_add_available_time_on_max_speed_forward_ms : g_add_available_time_on_max_speed_backward_ms)) / 1000.0;
			const double maxReachMm = maxSpeedMmS * availableTimeS;

			if (distMm > maxReachMm && maxReachMm > 1e-6)
			{
				const double startMm = FredorchSplinePlanner::mmForDevPos(posData, (double)curDev);
				const double reachableMm = startMm + direction * maxReachMm;
				int newTargetDev = FredorchSplinePlanner::devPosForMm(posData, reachableMm, maxDev);

				if (targetDev == newTargetDev)
				{
					newTargetDev += (direction == 1.0) ?  -10 : 10;
				}

				// Apply additional correction so that over time it converges to max device pose
				if (newTargetDev < curDev - 10)
				{
					newTargetDev += 10;
				}

				if (p_res_details)
				{
					*p_res_details += QString("WARNING: generate_fredorch_splined_funscript: targetDev unreachable "
						"curDev:%1 targetDev:%2->%3 setT:%4->strokeEndTime:%5 "
						"(dist:%6 mm, maxReach:%7 mm, maxSpeed:%8 mm/s, availableTimeS:%9s)\n")
						.arg(curDev)
						.arg(targetDev)
						.arg(newTargetDev)
						.arg(VideoTimeToStr(setT).c_str())
						.arg(VideoTimeToStr(strokeEndTime).c_str())
						.arg(distMm, 0, 'f', 1)
						.arg(maxReachMm, 0, 'f', 1)
						.arg(maxSpeedMmS, 0, 'f', 2)
						.arg(availableTimeS);
				}

				targetDev = newTargetDev;
				yRescaleNeeded = true;
			}
		}

		if (curDev == targetDev)
		{
			if (p_res_details)
			{
				*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: curDev %1 equals targetDev — no movement possible\n")
					.arg(curDev);
			}
			return res;
		}

		int min_segment_duration_ms = (origin[strokeEndId].second > origin[strokeStartId].second) ? min_segment_duration_forward_ms : min_segment_duration_backward_ms;

		//// temporal
		/*if (strokeIdOffsetFromOrigin + si == 102)
		{
			si = si;
		}*/

		if (setT > strokeEndTime)
		{
			if (p_res_details)
			{
				*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: set_time %1 ms is later than the stroke end time %2 ms\n").arg(setT).arg(strokeEndTime);
			}
			return res;
		}
		if ((strokeEndTime - setT) < 45)
		{
			if (p_res_details)
			{
				*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: resulting stroke duration %1 ms is below the 45 ms minimum\n").arg(strokeEndTime - setT);
			}
			return res;
		}

		// Linearly rescale all actions in [strokeStartId, strokeEndId] so the stroke
		// start lands exactly at set_time and the end keeps its original time.
		{
			const double spanOrig = (double)(strokeEndTime - origStartTime);
			const double spanNew = (double)(strokeEndTime - setT);

			if (spanNew < spanOrig)
			{
				double diff = (spanOrig - spanNew) / spanOrig;
				if (diff >= 0.5)
				{
					if (p_res_details)
					{
						*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: "
							"resulting stroke duration %1 ms smaller than target duration %2 on %3")
							.arg(spanNew)
							.arg(spanOrig)
							.arg(diff*100.0) + "%\n";
					}
					return res;
				}
			}

			if ((strokeEndTime - setT) < 45)
			{
				if (p_res_details)
				{
					*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: resulting stroke time %1 ms is below the 45 ms minimum\n").arg(strokeEndTime - setT);
				}
				return res;
			}

			if (spanOrig != spanNew)
			{
				for (int i = strokeStartId + 1; i < strokeEndId; i++)
				{
					const double rel = (spanOrig > 1e-6) ? ((double)(origin[i].first - origStartTime) / spanOrig) : 0.0;
					origin[i].first = (int)std::lround(setT + rel * spanNew);
				}
				origin[strokeStartId].first = setT;
			}
		}

		// -----------------------------------------------------------------
		// Y-axis rescaling: if set_device_pos differs from the computed
		// start device position, linearly rescale all origin .second values
		// so that the start point reflects set_device_pos and the end point
		// keeps its original .second. This adjusts the shape the DP planner
		// will approximate.
		// -----------------------------------------------------------------
		if (yRescaleNeeded)
		{
			const double startStrokeSecond = FredorchSplinePlanner::secondForDevPos(posData, (double)curDev, maxDev);
			const double endStrokeSecond = FredorchSplinePlanner::secondForDevPos(posData, (double)targetDev, maxDev);
			const double origStrokeStartSecond = origin[strokeStartId].second; // original, unmodified
			const double denom = origStrokeEndSecond - origStrokeStartSecond;
			if (std::abs(denom) > 1e-9)
			{
				for (int i = strokeStartId; i <= strokeEndId; i++)
				{
					const double relProgress = (origin[i].second - origStrokeStartSecond) / denom;
					origin[i].second = startStrokeSecond + relProgress * (endStrokeSecond - startStrokeSecond);
				}
			}
		}

		// -----------------------------------------------------------------
		// Iron-clad hold-zone detection on the rescaled origin.
		// A hold zone is a maximal contiguous run of origin points whose
		// position spread (max - min over the WHOLE run) stays within
		// max_hold_zone_epsilon and whose duration is at least
		// min_plateau_ms. Each zone is snapped vertically to the nearest
		// discrete device position; adjacent zones snapping to the same
		// position are merged (all points between them are one level).
		// -----------------------------------------------------------------
		struct HoldZone
		{
			int t0;  // origin time of the zone start
			int t1;  // origin time of the zone end
			int dev; // snapped device position
		};
		std::vector<HoldZone> holdZones;
		{
			const int nRuns = strokeEndId - strokeStartId; // number of intervals
			int i = 0;
			while (i < nRuns)
			{
				double sMin = origin[strokeStartId + i].second;
				double sMax = sMin;
				int j = i;
				while (j < nRuns)
				{
					const double sv = origin[strokeStartId + j + 1].second;
					const double newMin = (sv < sMin) ? sv : sMin;
					const double newMax = (sv > sMax) ? sv : sMax;
					if ((newMax - newMin) > (double)max_hold_zone_epsilon) break;
					sMin = newMin;
					sMax = newMax;
					j++;
				}
				if (j > i)
				{
					const int runT0 = origin[strokeStartId + i].first;
					const int runT1 = origin[strokeStartId + j].first;
					if ((runT1 - runT0) >= min_plateau_ms)
					{
						const double midSecond = (sMin + sMax) * 0.5;
						holdZones.push_back({ runT0, runT1,
							FredorchSplinePlanner::devPosForSecond(posData, midSecond, maxDev) });
					}
				}
				i = (j > i) ? j : (i + 1);
			}

			// Merge zones that snapped to the same device position: all
			// points between them are treated as one level.
			std::vector<HoldZone> merged;
			for (const auto& z : holdZones)
			{
				if (!merged.empty() && merged.back().dev == z.dev)
					merged.back().t1 = z.t1;
				else
					merged.push_back(z);
			}
			holdZones = merged;

			// -----------------------------------------------------------------
			// Contiguity filter: a slow monotonic ramp is NOT a hold. On such
			// a ramp the maximal-run detector emits a CHAIN of back-to-back
			// zones (zone[k].t1 == zone[k+1].t0, zero gap) at consecutive
			// device positions. That leaves each inter-zone movement with a
			// ~0 ms budget, so the device overshoots and every following
			// budget goes negative. A real hold is separated from its
			// neighbours by a genuine movement window. Drop any zone whose
			// gap to the previous hold (or stroke start) or to the next hold
			// (or stroke end) is below the minimum movement duration; those
			// runs are plain ramp fragments covered by the movement splines.
			// -----------------------------------------------------------------
			std::vector<HoldZone> real;
			const int strokeBodyStart = origin[strokeStartId].first;
			for (size_t k = 0; k < holdZones.size(); ++k)
			{
				const int prevEnd = (k > 0) ? holdZones[k - 1].t1 : strokeBodyStart;
				const int nextStart = (k + 1 < holdZones.size()) ? holdZones[k + 1].t0 : strokeEndTime;
				if ((((holdZones[k].t0 - prevEnd) >= min_move_duration_near_plateau_ms) || (holdZones[k].t0 == strokeBodyStart)) &&
					(((nextStart - holdZones[k].t1) >= min_move_duration_near_plateau_ms) || (holdZones[k].t1 == strokeEndTime)))
					real.push_back(holdZones[k]);
			}
			holdZones = real;

			// -----------------------------------------------------------------
			// Velocity filter: a slow monotonic ramp also produces short
			// "zones" (the maximal run is cut by the epsilon overflow, not by
			// a real pause), and the position keeps drifting at (roughly) the
			// same rate before and after such a zone. A genuine hold is nearly
			// flat inside and clearly slower than its flanking windows.
			// Drop a zone unless its internal velocity is less than half of
			// the best flanking velocity; boundary zones (at the stroke start
			// or end, e.g. turnaround plateaus) are kept if the one existing
			// flanking side is moving.
			// -----------------------------------------------------------------
			auto windowVelocity = [&](int wStartT, int wEndT) -> double
			{
				int a = strokeStartId;
				while (a < strokeEndId && origin[a].first < wStartT) a++;
				int b = a;
				while (b < strokeEndId && origin[b].first < wEndT) b++;
				const int dt = origin[b].first - origin[a].first;
				if (dt <= 0) return 0.0;
				const double dp = origin[b].second - origin[a].second;
				return (dp > 0.0) ? dp / dt : -dp / dt;
			};
			std::vector<HoldZone> flat;
			for (const auto& z : holdZones)
			{
				const double zVel = windowVelocity(z.t0, z.t1);
				const double preVel = windowVelocity(z.t0 - min_move_duration_near_plateau_ms, z.t0);
				const double postVel = windowVelocity(z.t1, z.t1 + min_move_duration_near_plateau_ms);
				const double bestFlank = (preVel > postVel) ? preVel : postVel;
				if (bestFlank > 0.0 && zVel < 0.5 * bestFlank)
					flat.push_back(z);
			}
			holdZones = flat;

			// -----------------------------------------------------------------
			// Flank correction: after the velocity filter a surviving zone may
			// still leave a flanking movement shorter than min_move_duration_
			// near_plateau_ms. Shrink such a zone (from its edges) so that every
			// adjacent movement reaches min_move_duration_near_plateau_ms.
			// Shrinking a zone only ever GROWS the neighbouring gaps, so this
			// relaxation is monotonic and always converges. A zone may be
			// shrunk down to g_min_plateau_result_ms; if even that is not
			// enough to satisfy both flanks, drop the zone entirely (its
			// whole duration is released into the moves).
			// -----------------------------------------------------------------
			{
				const int bodyStart = origin[strokeStartId].first;
				int guard = (int)holdZones.size() + 4;
				bool changed = true;
				while (changed && guard-- > 0)
				{
					changed = false;
					for (size_t k = 0; k < holdZones.size(); ++k)
					{
						const bool atStart = (holdZones[k].t0 == bodyStart);
						const bool atEnd = (holdZones[k].t1 == strokeEndTime);
						const int leftFlank = atStart ? min_move_duration_near_plateau_ms
							: (k > 0) ? (holdZones[k].t0 - holdZones[k - 1].t1)
									  : (holdZones[k].t0 - bodyStart);
						const int rightFlank = atEnd ? min_move_duration_near_plateau_ms
							: (k + 1 < holdZones.size()) ? (holdZones[k + 1].t0 - holdZones[k].t1)
														  : (strokeEndTime - holdZones[k].t1);
						int needLeft = 0;
						int needRight = 0;
						if (!atStart)
						{
							const int d = min_move_duration_near_plateau_ms - leftFlank;
							if (d > 0) needLeft = d;
						}
						if (!atEnd)
						{
							const int d = min_move_duration_near_plateau_ms - rightFlank;
							if (d > 0) needRight = d;
						}
						if (needLeft + needRight <= 0)
							continue; // flanks already satisfy the minimum
						const int dur = holdZones[k].t1 - holdZones[k].t0;
						const int maxShrink = dur - g_min_plateau_result_ms;
						if (maxShrink >= needLeft + needRight)
						{
							holdZones[k].t0 += needLeft;
							holdZones[k].t1 -= needRight;
							changed = true;
						}
						else
						{
							// Even the maximum allowable shrink cannot give both
							// flanks the required movement window: drop the zone.
							holdZones.erase(holdZones.begin() + (long)k);
							changed = true;
							break; // indices shifted, restart the pass
						}
					}
				}
			}
		}

		const double targetStrokeMs = static_cast<double>(strokeEndTime - setT);
		const int strokeStartT = setT;

		// Plan one movement sub-stroke between two frozen anchor positions.
		// First attempt: hold generation FORBIDDEN. Retry (only if the end
		// time deviation exceeds g_max_planned_time_deviation ms): holds ALLOWED. numSegs = min of the
		// user segment count and the grid interval count of the sub-range.
		// The candidate with the smallest end-time deviation is kept.
		auto planMovement = [&](int fromDev, int toDev, int moveTStart, int desiredEnd,
			std::vector<FredorchSplinePlanner::Segment>& outSegs, int* pMaxCheckedSegs) -> double
		{
			if (desiredEnd <= moveTStart)
			{
				if (p_res_details)
				{
					*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: desiredEnd:%1 <= moveTStart:%2\n")
						.arg(desiredEnd)
						.arg(moveTStart);
				}
				return 0.0;
			}

			const auto subGrid = FredorchSplinePlanner::gridBetween(posData, fromDev, toDev, maxDev);
			const int maxSegs = (int)subGrid.size() - 1;
			std::vector<FredorchSplinePlanner::Segment> best;
			double bestAccum = 0.0;
			double bestDev = std::numeric_limits<double>::infinity();

			if (maxSegs < 1)
			{
				if (p_res_details)
				{
					*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: maxSegs:%1 < 1\n")
						.arg(maxSegs);
				}
				return 0.0;
			}

			// Phase 1: no hold, try segment counts from high to low (step -1)
			// Phase 2: if phase 1 best deviation > g_max_planned_time_deviation ms, retry WITH hold,
			//          starting from 2*maxSegs down to 1 (step -1)
			{
				int minSegmentDurationMs = min_segment_duration_ms;
				if ((moveTStart == strokeStartTime) && (desiredEnd == strokeEndTime))
				{
					if (desiredEnd - moveTStart < min_segment_duration_ms)
					{
						minSegmentDurationMs = (2 * (desiredEnd - moveTStart)) / 3;
					}
					else if ((desiredEnd - moveTStart >=1.5 * min_segment_duration_ms) && (desiredEnd - moveTStart <= 2.2 * min_segment_duration_ms))
					{
						minSegmentDurationMs = min((3 * (desiredEnd - moveTStart)) / 8, min_segment_duration_ms);
					}
				}

				if (desiredEnd - moveTStart < minSegmentDurationMs)
				{
					if (p_res_details)
					{
						*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: (desiredEnd - moveTStart):%1 < minSegmentDurationMs:%2\n")
							.arg(desiredEnd - moveTStart)
							.arg(minSegmentDurationMs);
					}
					return 0.0;
				}
				const int baseSegs = ((moveTStart == strokeStartTime) && (desiredEnd == strokeEndTime)) ? max_segments : max_segments_between_plateaus;

				if (pMaxCheckedSegs) *pMaxCheckedSegs = 0;

				const int endMinSegmentDurationMs = min(50, min_segment_duration_ms);
				const int minSegmentDurationStepMs = 20;
				int startMinSegmentDurationMs = max(minSegmentDurationMs, endMinSegmentDurationMs);

				// Phase 1: allowHold = false
				for (double max_originspeed_diff = g_max_originspeed_diff; max_originspeed_diff <= 2.0; max_originspeed_diff += 0.25)
				{
					for (minSegmentDurationMs = startMinSegmentDurationMs; minSegmentDurationMs >= endMinSegmentDurationMs; minSegmentDurationMs -= ((minSegmentDurationMs >= endMinSegmentDurationMs + minSegmentDurationStepMs) ? minSegmentDurationStepMs :
						((minSegmentDurationMs > endMinSegmentDurationMs) ? minSegmentDurationMs - endMinSegmentDurationMs : 10)) )
					{
						const int segsStart = std::clamp(baseSegs, 1, min(maxSegs, (int)((desiredEnd - moveTStart) / minSegmentDurationMs)));

						for (int numSegs = segsStart; numSegs >= 1; numSegs--)
						{
							if (pMaxCheckedSegs)
							{
								if (*pMaxCheckedSegs < numSegs)
								{
									*pMaxCheckedSegs = numSegs;
								}
							}

							std::vector<FredorchSplinePlanner::Segment> cand;
							if (!FredorchSplinePlanner::planHalfStrokeDP(posData, spdData, origin,
								fromDev, toDev, moveTStart, desiredEnd, maxDev, numSegs, min_plateau_ms, cand, false, max_segments_between_plateaus, min_move_duration_near_plateau_ms, minSegmentDurationMs, max_originspeed_diff))
								continue;
							if (cand.empty())
								continue;

							double acc = 0.0;
							for (const auto& seg : cand) acc += seg.time_ms;
							const double dev = std::abs(acc - static_cast<double>(desiredEnd - moveTStart));
							if (dev < bestDev)
							{
								bestDev = dev;
								bestAccum = acc;
								best = cand;
							}
							if (bestDev <= g_max_planned_time_deviation)
								break; // good enough, stop phase 1
						}
						if (bestDev <= g_max_planned_time_deviation)
							break; // good enough, stop phase 1
					}
					if (bestDev <= g_max_planned_time_deviation)
						break; // good enough, stop phase 1
				}

				// Phase 2: allowHold = true (only if phase 1 was not good enough)
				if ((bestDev > g_max_planned_time_deviation_with_hold_zones) && (desiredEnd - moveTStart >= min_plateau_ms + min_move_duration_near_plateau_ms))
				{
					for (double max_originspeed_diff = g_max_originspeed_diff; max_originspeed_diff <= 2.0; max_originspeed_diff += 0.25)
					{
						for (int numSegs = 2 * maxSegs; numSegs >= 1; numSegs--)
						{
							if (pMaxCheckedSegs)
							{
								if (*pMaxCheckedSegs < numSegs)
								{
									*pMaxCheckedSegs = numSegs;
								}
							}

							std::vector<FredorchSplinePlanner::Segment> cand;
							if (!FredorchSplinePlanner::planHalfStrokeDP(posData, spdData, origin,
								fromDev, toDev, moveTStart, desiredEnd, maxDev, numSegs, min_plateau_ms, cand, true, max_segments_between_plateaus, min_move_duration_near_plateau_ms, min_segment_duration_ms, max_originspeed_diff))
								continue;
							if (cand.empty())
								continue;

							double acc = 0.0;
							for (const auto& seg : cand) acc += seg.time_ms;
							const double dev = std::abs(acc - static_cast<double>(desiredEnd - moveTStart));
							if (dev < bestDev)
							{
								bestDev = dev;
								bestAccum = acc;
								best = cand;
							}
							if (bestDev <= g_max_planned_time_deviation_with_hold_zones)
								break; // good enough, stop phase 2
						}
						if (bestDev <= g_max_planned_time_deviation_with_hold_zones)
							break; // good enough, stop phase 2
					}
				}
			}

			outSegs = best;
			return bestAccum;
		};

		fredorch_splined_data lastEntry;
		int curP = curDev;
		int curT = setT;
		std::vector<fredorch_splined_data> funscript_data_splined_single_stroke;

		// Emit a movement from the current position to toDev. The hold zone
		// (or the stroke end) sets the DESIRED end time of this movement; the
		// actual accumulated end re-anchors the following section.
		auto runMovement = [&](int toDev, int desiredEnd) -> bool
		{
			if (toDev == curP)
			{
				// No position change: the device is already at the target
				// position, so the interval is a single stop section.
				if (desiredEnd > curT)
				{
					setT = desiredEnd;
					lastEntry.device_pos = curP;
					lastEntry.device_speed = FredorchSplinePlanner::DEVICE_STOP_SPEED;
					lastEntry.expected_time_to_action_start = setT;
					lastEntry.expected_time_to_action_end = setT;
					funscript_data_splined_single_stroke.push_back(lastEntry);
				}
				curT = setT;
				return true;
			}

			std::vector<FredorchSplinePlanner::Segment> segs;
			int maxCheckedSegs = 0;
			const double acc = planMovement(curP, toDev, curT, desiredEnd, segs, &maxCheckedSegs);
			if (segs.empty())
			{
				if (p_res_details)
				{
					*p_res_details += QString("ERROR: generate_fredorch_splined_funscript: DP planner failed for movement %1 -> %2 in [%3..%4] ms\n")
						.arg(curP).arg(toDev).arg(curT).arg(desiredEnd);
				}
				return false;
			}
			if (p_res_details)
			{
				const double residual = (desiredEnd - curT) - acc;
				*p_res_details +=
					QString("generate_fredorch_splined_funscript: movement %1 -> %2: planned:%3 ms vs target:%4 ms "
						"(deviation:%5 ms, residual:%6 ms, segments:%7, maxCheckedSegs:%8)")
					.arg(curP)
					.arg(toDev)
					.arg(acc, 0, 'f', 0)
					.arg(desiredEnd - curT, 0, 'f', 0)
					.arg(std::abs(acc - static_cast<double>(desiredEnd - curT)), 0, 'f', 0)
					.arg(residual, 0, 'f', 0)
					.arg((int)segs.size())
					.arg(maxCheckedSegs);
				// Per-segment breakdown: pos | speed(STOP?) | time_ms | cum_time
				QString segDump;
				double cum = 0.0;
				for (const auto& sg : segs)
				{
					cum += sg.time_ms;
					segDump += QString(" | %1:%2:%3")
						.arg(sg.dev_pos)
						.arg((sg.dev_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED) ? "STOP" : QString::number(sg.dev_speed))
						.arg(sg.time_ms, 0, 'f', 0)
						;
					segDump += QString("(@%1)").arg(cum, 0, 'f', 0);
				}
				*p_res_details += segDump + "\n";
			}

			for (const auto& seg : segs)
			{
				lastEntry.expected_time_to_action_start = setT;
				setT += seg.time_ms;
				lastEntry.device_pos = seg.dev_pos;
				lastEntry.device_speed = seg.dev_speed;
				lastEntry.expected_time_to_action_end = setT;
				funscript_data_splined_single_stroke.push_back(lastEntry);
			}

			curT = setT; // the actual end of the movement re-anchors the hold
			curP = toDev;
			return true;
		};

		for (const auto& hz : holdZones)
		{
			// 1) Movement to the hold-zone position; the zone sets the
			//    DESIRED end time of this left movement.
			if (!runMovement(hz.dev, hz.t0))
				return false;

			// 2) The hold itself: its start follows the actual end of the
			//    left movement (allowed drift), it keeps its FIXED duration,
			//    and its end rigidly starts the right movement.
			const int holdEnd = curT + (hz.t1 - hz.t0);
			setT = holdEnd;
			lastEntry.device_pos = hz.dev;
			lastEntry.device_speed = FredorchSplinePlanner::DEVICE_STOP_SPEED;
			lastEntry.expected_time_to_action_start = -1;
			lastEntry.expected_time_to_action_end = setT;
			funscript_data_splined_single_stroke.push_back(lastEntry);
			curT = setT;
			curP = hz.dev;
		}

		// Final movement to the stroke end position (no zones / last piece).
		if (!runMovement(targetDev, strokeEndTime))
			return false;

		// Merging hold zones
		if (!funscript_data_splined_single_stroke.empty())
		{
			size_t write_idx = 0;

			for (size_t read_idx = 1; read_idx < funscript_data_splined_single_stroke.size(); ++read_idx)
			{
				auto& prev = funscript_data_splined_single_stroke[write_idx];
				const auto& curr = funscript_data_splined_single_stroke[read_idx];

				if (prev.device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED &&
					curr.device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
				{
					if (prev.device_pos != curr.device_pos)
					{
						if (p_res_details)
						{
							*p_res_details += QString("Hold zone merge error: adjacent stop segments have different device_pos (%1 != %2) at time %3..%4\n")
								.arg(prev.device_pos)
								.arg(curr.device_pos)
								.arg(VideoTimeToStr(prev.expected_time_to_action_start).c_str())
								.arg(VideoTimeToStr(curr.expected_time_to_action_end).c_str());
						}
						return res;
					}

					// Merge: extend the end of the previous segment to the end of the current one
					prev.expected_time_to_action_end = curr.expected_time_to_action_end;
				}
				else
				{
					++write_idx;
					if (write_idx != read_idx)
					{
						funscript_data_splined_single_stroke[write_idx] = curr;
					}
				}
			}

			funscript_data_splined_single_stroke.resize(write_idx + 1);
		}

		// Fixing hold zones times and checking theirs durations
		if (!funscript_data_splined_single_stroke.empty())
		{
			for (size_t i = 0; i < funscript_data_splined_single_stroke.size(); ++i)
			{
				auto& seg = funscript_data_splined_single_stroke[i];

				if (seg.device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED)
					continue;

				// If there is a previous segment before a hold zone — align the seam to its end
				if (i > 0)
				{
					seg.expected_time_to_action_start =
						funscript_data_splined_single_stroke[i - 1].expected_time_to_action_end;
				}
				else
				{
					seg.expected_time_to_action_start = strokeStartT;
				}

				const int hold_dur = seg.expected_time_to_action_end - seg.expected_time_to_action_start;
				if (hold_dur < g_min_plateau_result_ms)
				{
					if (p_res_details)
					{
						*p_res_details += QString("Hold zone duration too short at stroke %1 (%2 ms < %3 ms, time %4..%5)\n")
							.arg(strokeIdOffsetFromOrigin + si)
							.arg(hold_dur)
							.arg(g_min_plateau_result_ms)
							.arg(VideoTimeToStr(seg.expected_time_to_action_start).c_str())
							.arg(VideoTimeToStr(seg.expected_time_to_action_end).c_str());
					}
					return res;
				}
			}
		}

		// Checking max segments and movements durations in sub moves in stroke
		if (!funscript_data_splined_single_stroke.empty())
		{
			int move_start_id = -1, move_end_id = -1;
			std::vector <QPair<int, int>> sub_moves;

			for (int i = 0; i < funscript_data_splined_single_stroke.size(); ++i)
			{
				if (funscript_data_splined_single_stroke[i].device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED)
				{
					if (move_start_id == -1)
					{
						move_start_id = i;
						move_end_id = -1;
					}
				}
				else
				{
					if (move_start_id != -1)
					{
						move_end_id = i - 1;
						sub_moves.emplace_back(move_start_id, move_end_id);
					}
					move_start_id = -1;
					move_end_id = -1;
				}
			}
			if (move_start_id > 0)
			{
				move_end_id = funscript_data_splined_single_stroke.size() - 1;
				sub_moves.emplace_back(move_start_id, move_end_id);
			}

			if (sub_moves.size() > 0)
			{
				for (auto& move : sub_moves)
				{
					move_start_id = move.first;
					move_end_id = move.second;
					int segments_between_plateaus = move_end_id - move_start_id + 1;

					if (segments_between_plateaus > max_segments_between_plateaus)
					{
						if (p_res_details)
						{
							*p_res_details += QString("Sub-movement exceeds max slot limit (%1 > %2 segments) ending at stroke %3 (time %4..%5)\n")
								.arg(segments_between_plateaus)
								.arg(max_segments_between_plateaus)
								.arg(strokeIdOffsetFromOrigin + si)
								.arg(VideoTimeToStr(funscript_data_splined_single_stroke[move_start_id].expected_time_to_action_start).c_str())
								.arg(VideoTimeToStr(funscript_data_splined_single_stroke[move_end_id].expected_time_to_action_end).c_str());
						}
						return res;
					}

					const int move_dur = funscript_data_splined_single_stroke[move_end_id].expected_time_to_action_end - funscript_data_splined_single_stroke[move_start_id].expected_time_to_action_start;
					if (move_dur < g_min_move_duration_near_plateau_result_ms)
					{
						if (p_res_details)
						{
							*p_res_details += QString("Move duration near plateau too short at stroke %1 (%2 ms < %3 ms, time %4..%5)\n")
								.arg(strokeIdOffsetFromOrigin + si)
								.arg(move_dur)
								.arg(g_min_move_duration_near_plateau_result_ms)
								.arg(VideoTimeToStr(funscript_data_splined_single_stroke[move_start_id].expected_time_to_action_start).c_str())
								.arg(VideoTimeToStr(funscript_data_splined_single_stroke[move_end_id].expected_time_to_action_end).c_str());
						}
						return res;
					}
				}
			}
			else
			{
				if (funscript_data_splined_single_stroke.size() > max_segments)
				{
					if (p_res_details)
					{
						*p_res_details += QString("Move without any holds has too many segments at stroke %1 (%2 > %3, time %4..%5)\n")
							.arg(strokeIdOffsetFromOrigin + si)
							.arg(funscript_data_splined_single_stroke.size())
							.arg(max_segments)
							.arg(VideoTimeToStr(funscript_data_splined_single_stroke[move_start_id].expected_time_to_action_start).c_str())
							.arg(VideoTimeToStr(funscript_data_splined_single_stroke[move_end_id].expected_time_to_action_end).c_str());
					}
					return res;
				}
			}
		}

		// Alignig stroke time end by using last hold zone
		if (!funscript_data_splined_single_stroke.empty())
		{
			// Find the last hold segment in the current stroke
			int last_hold_idx = -1;
			for (int i = static_cast<int>(funscript_data_splined_single_stroke.size()) - 1; i >= 0; --i)
			{
				if (funscript_data_splined_single_stroke[i].device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
				{
					last_hold_idx = i;
					break;
				}
			}

			if (last_hold_idx >= 0)
			{
				const int current_stroke_end = funscript_data_splined_single_stroke.back().expected_time_to_action_end;
				const int time_diff = strokeEndTime - current_stroke_end; // > 0 means stretch, < 0 means compress

				if (time_diff != 0)
				{
					auto& last_hold = funscript_data_splined_single_stroke[last_hold_idx];
					const int current_hold_dur = last_hold.expected_time_to_action_end - last_hold.expected_time_to_action_start;
					const int new_hold_dur = current_hold_dur + time_diff;

					// Calculate the actual delta to apply:
					// - if stretching (time_diff > 0), apply the full delta
					// - if compressing (time_diff < 0), do not go below min_plateau_ms
					int applied_delta = 0;
					if (new_hold_dur >= min_plateau_ms)
					{
						applied_delta = time_diff;
					}
					else if (current_hold_dur > min_plateau_ms)
					{
						applied_delta = min_plateau_ms - current_hold_dur; // compress exactly to the min_plateau_ms boundary
					}

					if (applied_delta != 0)
					{
						last_hold.expected_time_to_action_end += applied_delta;

						// Shift the time boundaries of all movement segments that come AFTER this hold zone
						for (size_t j = last_hold_idx + 1; j < funscript_data_splined_single_stroke.size(); ++j)
						{
							funscript_data_splined_single_stroke[j].expected_time_to_action_start += applied_delta;
							funscript_data_splined_single_stroke[j].expected_time_to_action_end += applied_delta;
						}
					}
				}
			}
		}

		// Final-speed correction: if the final movement after the last hold
		// consists of exactly ONE move segment, recompute its speed from the
		// original trajectory's average velocity over that segment's window and
		// adopt it when the last hold can absorb the resulting duration change.
		// The stroke end time stays fixed: trimming/lengthening the final move
		// is balanced by the opposite change of the last hold duration.
		if (!funscript_data_splined_single_stroke.empty())
		{
			// Locate the last hold segment in the current stroke.
			int last_hold_idx = -1;
			for (int i = static_cast<int>(funscript_data_splined_single_stroke.size()) - 1; i >= 0; --i)
			{
				if (funscript_data_splined_single_stroke[i].device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
				{
					last_hold_idx = i;
					break;
				}
			}

			// "Final movement after the last hold consists of 1 element":
			// the last hold must be at size-2 and the back element the sole
			// trailing move.
			if (last_hold_idx >= 0 &&
				static_cast<int>(funscript_data_splined_single_stroke.size()) - last_hold_idx == 2)
			{
				auto& lastHold = funscript_data_splined_single_stroke[last_hold_idx];
				auto& fin = funscript_data_splined_single_stroke.back();
				const int prevDev = lastHold.device_pos;
				const int toDev = fin.device_pos;
				const int winStart = lastHold.expected_time_to_action_end;
				const int winEnd = fin.expected_time_to_action_end;

				const double mt = FredorchSplinePlanner::mmTotal(posData, maxDev);
				const double refMmStart = std::clamp(
					std::clamp(FredorchSplinePlanner::sampleOriginSecondAt(origin, winStart), 0.0, 100.0) / 100.0 * mt, 0.0, 1e9);
				const double refMmEnd = std::clamp(
					std::clamp(FredorchSplinePlanner::sampleOriginSecondAt(origin, winEnd), 0.0, 100.0) / 100.0 * mt, 0.0, 1e9);
				const double avgRefSpeed = std::abs(refMmEnd - refMmStart) / ((winEnd - winStart) / 1000.0);

				// Nearest device speed to the reference average velocity.
				int newSpeed = fin.device_speed;
				double bestDist = std::numeric_limits<double>::infinity();
				for (const auto& sp : spdData)
				{
					const double d = std::abs(sp.second - avgRefSpeed);
					if (d < bestDist)
					{
						bestDist = d;
						newSpeed = sp.first;
					}
				}

				while (newSpeed < fin.device_speed)
				{
					const int curDur = fin.expected_time_to_action_end - fin.expected_time_to_action_start;
					const int newDur = (int)std::lround(
						FredorchSplinePlanner::calcSegmentTimeMs(posData, spdData, prevDev, toDev, newSpeed));
					const int holdDur = lastHold.expected_time_to_action_end - lastHold.expected_time_to_action_start;
					const int newHoldDur = holdDur + curDur - newDur;

					// Adopt only when the last hold stays at/above the plateau
					// minimum; otherwise keep the DP-chosen final speed.
					if (newHoldDur >= min_plateau_ms)
					{
						lastHold.expected_time_to_action_end += (curDur - newDur);
						fin.expected_time_to_action_start = lastHold.expected_time_to_action_end;
						fin.expected_time_to_action_end = fin.expected_time_to_action_start + newDur;
						fin.device_speed = newSpeed;

						if (p_res_details)
							*p_res_details +=
								QString("\n\tgenerate_fredorch_splined_funscript: final-speed fix: to%1 newSpeed:%2 avgRef:%3 mm/s | hold %4->%5 ms | final %6->%7 ms")
								.arg(toDev).arg(newSpeed)
								.arg(avgRefSpeed, 0, 'f', 1)
								.arg(holdDur).arg(newHoldDur)
								.arg(curDur).arg(newDur);
						break;
					}

					newSpeed++;
				}
			}
		}

		// Cheking stroke time end diff
		if (!funscript_data_splined_single_stroke.empty())
		{
			int diff = funscript_data_splined_single_stroke.back().expected_time_to_action_end - strokeEndTime;

			if (std::abs(diff) > g_max_result_time_deviation)
			{
				if (p_res_details)
				{
					*p_res_details += QString("Splined stroke:%1 time end diff:%2>g_max_result_time_deviation:%3, orig end time:%4\n")
						.arg(strokeIdOffsetFromOrigin + si)
						.arg(diff)
						.arg(g_max_result_time_deviation)
						.arg(VideoTimeToStr(strokeEndTime).c_str());
				}
				return res;
			}
		}

		// Cheking stroke duration
		if (!funscript_data_splined_single_stroke.empty())
		{
			const double origDuration = (double)(strokeEndTime - origStartTime);
			const double splinedDuration = (double)(funscript_data_splined_single_stroke.back().expected_time_to_action_end - strokeStartTime);

			if (splinedDuration < origDuration)
			{
				double diff = (origDuration - splinedDuration) / origDuration;
				if (diff >= 0.5)
				{
					if (p_res_details)
					{
						*p_res_details += QString("Splined stroke:%1 duration:%2 ms smaller than funscript original duration:%3 with diff:%4, original end time:%5\n")
							.arg(strokeIdOffsetFromOrigin + si)
							.arg(splinedDuration)
							.arg(origDuration)
							.arg(diff)
							.arg(VideoTimeToStr(strokeEndTime).c_str());
					}
					return res;
				}
			}

			if (splinedDuration < min_stroke_duration_ms)
			{
				if (p_res_details)
				{
					*p_res_details += QString("Splined stroke:%1 duration %2 < %3 minimal supported duration : funscript original duration:%4, original end time:%5\n")
						.arg(strokeIdOffsetFromOrigin + si)
						.arg(splinedDuration)
						.arg(min_stroke_duration_ms)
						.arg(origDuration)
						.arg(VideoTimeToStr(strokeEndTime).c_str());
				}
				return res;
			}
		}

		if (!funscript_data_splined_single_stroke.empty())
		{
			funscript_data_splined.append_range(funscript_data_splined_single_stroke);

			if (p_res_details)
			{
				int total_duration = funscript_data_splined.back().expected_time_to_action_end - funscript_data_splined.front().expected_time_to_action_start;
				int hold_zones = 0;

				for (auto& seg : funscript_data_splined)
				{
					if (seg.device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
					{
						hold_zones++;
					}
				}

				*p_res_details +=
					QString("generate_fredorch_splined_funscript: stroke %1 -> %2: total_duration:%3 ms vs target:%4 ms (deviation:%5 ms, hold_zones:%6, segments:%7)\n")
					.arg(curDev).arg(targetDev)
					.arg(total_duration, 0, 'f', 0).arg(targetStrokeMs, 0, 'f', 0)
					.arg(std::abs(static_cast<double>(total_duration) - targetStrokeMs), 0, 'f', 0).arg(hold_zones)
					.arg(funscript_data_splined.size());
			}

			return true;
		}
		else
		{
			return res;
		}
	};

	// Each stroke boundary is pre-computed in ffd.stroke_end_ids:
	// stroke k spans [stroke_end_ids[k-1] (or strokeStartId for k=0), stroke_end_ids[k]].
	const int num_strokes = (int)strokes_info.size();
	for (int si = 0; si < num_strokes; si++)
	{
		strokeEndId = strokes_info[si].stroke_end_id;
		if (strokeEndId <= strokeStartId)
			continue; // skip strokes entirely located before strokeStartId

		if (!planStroke(si))
			return res;
		movements++;
		if ((num_movements > 0) && (movements >= num_movements))
			break;

		strokeStartId = strokeEndId;
	}

	res = true;
	return res;
}

// Saves the generated splined funscript as a standard funscript JSON file.
// Device positions are converted back to funscript pos (0-100) using the
// non-linear mm calibration: pos = 100 - round(secondForDevPos(device_pos)).
bool save_splined_funscript(QString save_path, const std::vector<fredorch_splined_data>& funscript_data_splined, int start_time, double start_device_pos, const fredorch_data& fd)
{
	double max_device_pos = start_device_pos;
	bool res = false;
	std::vector<fredorch_splined_data> fds;

	for (auto& fsd : funscript_data_splined)
	{
		if (fsd.device_pos > max_device_pos)
		{
			max_device_pos = fsd.device_pos;
		}
	}

	fds.emplace_back(start_device_pos, FredorchSplinePlanner::DEVICE_STOP_SPEED, start_time, start_time);
	fds.append_range(funscript_data_splined);

	if (fds.empty())
	{
		show_msg("ERROR: splined funscript data is empty, nothing to save");
		return res;
	}
	if (fd.positions_data.empty())
	{
		show_msg("ERROR: fredorch positions statistics data is empty, cannot save splined funscript");
		return res;
	}

	const auto& posData = fd.positions_data;
	const int maxDev = (int)std::round(max_device_pos);

	QString result_funscript = "{\"actions\":[";
	const int size = (int)fds.size();
	for (int id = 0; id < size; id++)
	{
		const double second = FredorchSplinePlanner::secondForDevPos(posData, (double)fds[id].device_pos, maxDev);
		const int pos = qBound(0, (int)qRound(100.0 - second), 100);
		result_funscript += QString("{\"at\":%1,\"pos\":%2}").arg(fds[id].expected_time_to_action_end).arg(pos);
		if (id < size - 1)
		{
			result_funscript += ",";
		}
	}
	result_funscript += "]}";

	save_text_to_file(save_path, result_funscript, QFile::WriteOnly | QFile::Text);
	res = true;
	return res;
}

// Save frames data history as a funscript file.
// video_pos_in_ms is preserved as the "at" field.
// res_pos is computed by normalizing pos to [0..100] using global min/max:
//   res_pos = 100 - round(((pos - min_pos) * 100) / (max_pos - min_pos))
bool save_frames_data_history_funscript(QString save_path, const std::pmr::deque<FrameData>& frames_data_history, fredorch_data& fd)
{
	bool res = false;

	if (frames_data_history.empty())
	{
		show_msg("ERROR: frames data history is empty, nothing to save");
		return res;
	}

	// Find global min and max pos across all frames
	double min_pos = 0;
	double max_pos = 10;

	for (const auto& fd : frames_data_history)
	{
		if (fd.pos < min_pos) min_pos = fd.pos;
		if (fd.pos > max_pos) max_pos = fd.pos;
	}

	const double range = (max_pos - min_pos);

	QString result_funscript = "{\"actions\":[";
	const int size = (int)frames_data_history.size();
	int id = 0;
	for (const auto& frame : frames_data_history)
	{
		int res_pos;
		if (range < 1e-9)
		{
			res_pos = 100;
		}
		else
		{
			res_pos = (int)(100 - (((frame.pos - min_pos) * 100.0) / range));
		}
		res_pos = qBound(0, res_pos, 100);
		result_funscript += QString("{\"at\":%1,\"pos\":%2}").arg(frame.video_pos_in_ms).arg(res_pos);
		if (id < size - 1)
		{
			result_funscript += ",";
		}
		id++;
	}
	result_funscript += "]}";

	save_text_to_file(save_path, result_funscript, QFile::WriteOnly | QFile::Text);
	res = true;
	return res;
}

// Dump the raw splined data (device_pos, device_speed, expected_time_to_action_end)
// to a CSV file with a header line, for offline analysis / debugging.
void save_splined_data_csv(QString save_path, const std::vector<fredorch_splined_data>& funscript_data_splined)
{
	if (funscript_data_splined.empty())
	{
		show_msg("WARNING: splined data is empty, nothing to dump to CSV");
		return;
	}
	auto get_str_for_time = [](int time_in_ms) {
		return QString("%1(%2)")
			.arg(time_in_ms)
			.arg(VideoTimeToStr(time_in_ms).c_str());
	};
	QString csv = "device_pos,device_speed,expected_time_to_action_start,expected_time_to_action_end";
	const int size = (int)funscript_data_splined.size();
	for (int id = 0; id < size; id++)
	{
		csv += QString("\n%1,%2,%3,%4")
			.arg(funscript_data_splined[id].device_pos)
			.arg(funscript_data_splined[id].device_speed)
			.arg(get_str_for_time(funscript_data_splined[id].expected_time_to_action_start))
			.arg(get_str_for_time(funscript_data_splined[id].expected_time_to_action_end));
	}

	save_text_to_file(save_path, csv, QFile::WriteOnly | QFile::Text);
}

bool get_fredorch_statistics_data(fredorch_data& fd)
{
	bool res = false;
	int max_speed = g_pW->m_fredorch->clampSpeed(g_pW->ui->endFredorchSpeed->text().toInt());
	int max_pos = g_pW->m_fredorch->quantizePosition(g_pW->ui->maxFredorchPos->text().toInt());
	fredorch_statistics_data fsd;
	std::vector<fredorch_statistics_data> fs;
	fd.positions_data.clear();
	fd.speeds_data.clear();

	for (int end_pos = 10; end_pos <= max_pos; end_pos +=10)
	{
		fs.clear();

		QDomDocument doc("data");
		QString fpath = g_root_dir + QString("\\data\\fredorch_positions_statistics_data_%1.txt").arg(end_pos);
		QFile xmlFile(fpath);
		if (!xmlFile.open(QIODevice::ReadOnly))
		{
			error_msg(QString("Missed required speed statistics file: %1").arg(fpath));
			return res;
		}
		if (!doc.setContent(&xmlFile))
		{
			xmlFile.close();
			error_msg(QString("Incorrect xml data in file: %1").arg(fpath));
			return res;
		}
		xmlFile.close();

		QDomElement docElem = doc.documentElement();

		QDomNode n = docElem.firstChild();
		while (!n.isNull()) {
			QDomElement e = n.toElement(); // try to convert the node to an element.
			if (!e.isNull()) {
				QString tag_name = e.tagName();

				if (tag_name.contains("sub_data_"))
				{
					fsd.pos = e.attribute("pos").toDouble();
					fsd.time_ms = e.attribute("time_ms").toInt();
					fs.push_back(fsd);
				}
			}
			n = n.nextSibling();
		}

		const auto [minIt, maxIt] = std::minmax_element(
			fs.begin(),
			fs.end(),
			[](const fredorch_statistics_data& a, const fredorch_statistics_data& b) {
				return a.pos < b.pos;
			});

		fd.positions_data.emplace_back(end_pos, maxIt->pos - minIt->pos);
	}

	int device_pos = fd.positions_data[fd.positions_data.size() - 1].first;
	double device_max_range = fd.positions_data[fd.positions_data.size() - 1].second;

	for (int speed = 0; speed <= max_speed; speed++)
	{
		fs.clear();

		QDomDocument doc("data");
		QString fpath = g_root_dir + QString("\\data\\fredorch_speed_statistics_data_%1.txt").arg(speed);
		QFile xmlFile(fpath);
		if (!xmlFile.open(QIODevice::ReadOnly))
		{
			error_msg(QString("Missed required speed statistics file: %1").arg(fpath));
			return res;
		}
		if (!doc.setContent(&xmlFile))
		{
			xmlFile.close();
			error_msg(QString("Incorrect xml data in file: %1").arg(fpath));
			return res;
		}
		xmlFile.close();

		QDomElement docElem = doc.documentElement();

		QDomNode n = docElem.firstChild();
		while (!n.isNull()) {
			QDomElement e = n.toElement(); // try to convert the node to an element.
			if (!e.isNull()) {
				QString tag_name = e.tagName();

				if (tag_name.contains("sub_data_"))
				{
					fsd.pos = e.attribute("pos").toDouble();
					fsd.time_ms = e.attribute("time_ms").toInt();
					fs.push_back(fsd);
				}
			}
			n = n.nextSibling();
		}

		const auto [minIt, maxIt] = std::minmax_element(
			fs.begin(),
			fs.end(),
			[](const fredorch_statistics_data& a, const fredorch_statistics_data& b) {
				return a.pos < b.pos;
			});

		double max_pos_dif = maxIt->pos - minIt->pos;

		if (std::abs(max_pos_dif - device_max_range) / device_max_range > 0.2)
		{
			error_msg(QString("max_pos_dif: %1 !~= device_max_range: %2\n"
						"according fredorch_positions_statistics_data_%3.txt\n"
						"in file: %4")
				.arg(max_pos_dif)
				.arg(device_max_range)
				.arg(device_pos)
				.arg(fpath));
			return res;
		}

		const double lowThresh = minIt->pos + 0.20 * max_pos_dif;
		const double highThresh = minIt->pos + 0.80 * max_pos_dif;

		enum class State { WaitStart, GoingUp, GoingDown };
		State st = State::WaitStart;
		int64_t tCrossLow = 0;
		int64_t tCrossHigh = 0;

		double sumSpeed = 0.0;
		int segments = 0, req_segments;

		for (const auto& s : fs)
		{
			if (st == State::WaitStart)
			{
				if (s.pos <= lowThresh)
				{
					tCrossLow = s.time_ms;
					st = State::GoingUp;
				}
			}
			else if (st == State::GoingUp)
			{
				if (s.pos >= highThresh)
				{
					const int64_t dt = s.time_ms - tCrossLow;
					++segments;
					tCrossHigh = s.time_ms;
					st = State::GoingDown;
				}
			}
			else if (st == State::GoingDown)
			{
				if (s.pos <= lowThresh)
				{
					const int64_t dt = s.time_ms - tCrossHigh;
					++segments;
					tCrossLow = s.time_ms;
					st = State::GoingUp;
				}
			}
		}

		if (speed <= 3)
		{
			req_segments = 2 * 2;
		}
		else
		{
			req_segments = 5 * 2;
		}

		if (segments != req_segments)
		{
			error_msg(QString(
				"Incorrect number of segments: %1 != %2 in: %3")
				.arg(segments)
				.arg(req_segments)
				.arg(fpath));
		}

		__int64 start_time_ms = -1, end_time_ms = -1;
		double pos_start = fs[0].pos, pos_end = fs[fs.size() - 1].pos;

		for (int i = 1; i < fs.size(); i++)
		{
			if ((fs[i].pos >= 1.8 + pos_start) ||
				((fs[i].pos >= 1.0 + pos_start) &&
					(((i < fs.size() - 1) && (fs[i + 1].pos > fs[i].pos)) &&
						(fs[i].pos > fs[i - 1].pos))
				))
			{
				start_time_ms = fs[i - 1].time_ms;
				break;
			}
		}

		for (int i = 1; i < fs.size(); i++)
		{
			if (fs[i].time_ms >= tCrossLow)
			{
				if (fs[i].pos <= 1.0 + max(pos_end, 0.0))
				{
					end_time_ms = fs[i].time_ms;
					break;
				}
			}
		}

		fd.speeds_data.emplace_back(speed, ((device_max_range * segments) * 1000.0)/(end_time_ms - start_time_ms));
	}
}

bool get_speed_statistics_data(speeds_data &all_speeds_data)
{
	bool res = false;
	statistics_data sub_data{0, 0, -1};

	int avg_time_delay_N = 0;
	g_avg_time_delay = 0;
	for (int speed = 1; speed <= 100; speed++)
	{
		speed_data &speed_data = all_speeds_data.speed_data_vector[speed - 1];
		QDomDocument doc("data");
		QString fpath = g_root_dir + QString("\\data\\speed_statistics_data_%1.txt").arg(speed);
		QFile xmlFile(fpath);
		if (!xmlFile.open(QIODevice::ReadOnly))
		{
			error_msg(QString("Missed required speed statistics file: %1").arg(fpath));
			return res;
		}
		if (!doc.setContent(&xmlFile))
		{
			xmlFile.close();
			error_msg(QString("Incorrect xml data in file: %1").arg(fpath));
			return res;
		}
		xmlFile.close();

		QDomElement docElem = doc.documentElement();

		QDomNode n = docElem.firstChild();
		while (!n.isNull()) {
			QDomElement e = n.toElement(); // try to convert the node to an element.
			if (!e.isNull()) {
				QString tag_name = e.tagName();

				if (tag_name.contains("sub_data_"))
				{
					// <sub_data_0 dt_video="66" dt_gtc="31" dpos="0"/>
					sub_data.dpos = e.attribute("dpos").toDouble();
					sub_data.dt_gtc = e.attribute("dt_gtc").toInt();
					speed_data.speed_statistics_data.push_back(sub_data);
				}
			}
			n = n.nextSibling();
		}

		double dpos;
		int dt_gtc;
		int end_i = -1;

		// skip first 2 seconds (treating that 2 seconds is enough for accelerate to full speed)
		dt_gtc = 0;
		for (int i = 0; i < speed_data.speed_statistics_data.size() - 1; i++)
		{
			dt_gtc += speed_data.speed_statistics_data[i].dt_gtc;
			if (dt_gtc >= 2000)
			{
				end_i = i;
				break;
			}
		}

		if (end_i == -1)
		{
			error_msg(QString("ERROR: got end_i == -1 in file: %1").arg(fpath));
			return res;
		}

		dpos = 0;
		dt_gtc = 0;
		for (int i = speed_data.speed_statistics_data.size() - 1; i > end_i; i--)
		{
			dt_gtc += speed_data.speed_statistics_data[i].dt_gtc;
			dpos += speed_data.speed_statistics_data[i].dpos;
			if (dt_gtc > 5000)
			{
				break;
			}
		}

		if (dt_gtc == 0)
		{
			error_msg(QString("ERROR: got dt_gtc == 0 (1) in file: %1").arg(fpath));
			return res;
		}

		speed_data.total_average_speed = (dpos * 1000.0) / (double)dt_gtc;

		if (speed >= 40)
		{
			dt_gtc = 0;
			for (int i = 1; i < speed_data.speed_statistics_data.size(); i++)
			{
				dt_gtc += speed_data.speed_statistics_data[i].dt_gtc;
			}
			int avg_dt_gtc = dt_gtc / (speed_data.speed_statistics_data.size() - 1);
			double min_dpos = 1.0 * ((double)avg_dt_gtc / 16.0);

			dt_gtc = 0;

			const int inst_speed_N = 4;
			double inst_speed_dpos, inst_speed;
			int inst_speed_dt_gtc, min_i = 0;

			for (int i = 0; i < speed_data.speed_statistics_data.size() - inst_speed_N; i++)
			{
				if (speed_data.speed_statistics_data[i].dpos >= min_dpos)
				{
					min_i = i;
					break;
				}
				else
				{
					dt_gtc += speed_data.speed_statistics_data[i].dt_gtc;
				}
			}

			for (int i = min_i; i < speed_data.speed_statistics_data.size() - inst_speed_N; i++)
			{
				dt_gtc += speed_data.speed_statistics_data[i].dt_gtc;

				inst_speed_dpos = 0.0;
				inst_speed_dt_gtc = 0;
				for (int j = 0; j < inst_speed_N; j++)
				{
					inst_speed_dpos += speed_data.speed_statistics_data[i + j].dpos;
					inst_speed_dt_gtc += speed_data.speed_statistics_data[i + j].dt_gtc;
				}

				inst_speed = (inst_speed_dpos * 1000.0) / (double)inst_speed_dt_gtc;

				if (inst_speed >= speed_data.total_average_speed * 0.7)
				{
					break;
				}
			}

			if (dt_gtc == 0)
			{
				error_msg(QString("ERROR: got dt_gtc == 0 (2) in file: %1").arg(fpath));
				return res;
			}

			speed_data.time_delay = dt_gtc;
			avg_time_delay_N++;
			g_avg_time_delay += speed_data.time_delay;
		}
		else
		{
			speed_data.time_delay = -1;
		}
	}

	g_avg_time_delay = g_avg_time_delay / avg_time_delay_N;

	int s = 0;
	avg_time_delay_N = 0;
	for (int speed = 1; speed <= 100; speed++)
	{
		speed_data& speed_data = all_speeds_data.speed_data_vector[speed - 1];

		if (speed_data.time_delay != -1)
		{
			s += pow2(speed_data.time_delay - g_avg_time_delay);
			avg_time_delay_N++;
		}
	}
	s = sqrt(s / avg_time_delay_N);
	g_avg_time_delay += s;

	int speed = 1;
	while (speed <= 100 - 1)
	{
		if (all_speeds_data.speed_data_vector[speed - 1].total_average_speed > all_speeds_data.speed_data_vector[speed].total_average_speed)
		{
			int tmp = all_speeds_data.speed_data_vector[speed].total_average_speed;
			all_speeds_data.speed_data_vector[speed].total_average_speed = all_speeds_data.speed_data_vector[speed - 1].total_average_speed;
			all_speeds_data.speed_data_vector[speed - 1].total_average_speed = tmp;
			speed = 0;
		}
		speed++;
	}

	res = true;
	return res;
}

int get_avg_hismith_speed(speeds_data& all_speeds_data, int speed)
{
	int h_speed = 0;

	if (speed > 0)
	{
		h_speed = 1;
		while (h_speed <= 100)
		{
			if (speed <= all_speeds_data.speed_data_vector[h_speed - 1].total_average_speed)
			{
				break;
			}
			h_speed++;
		}
	}

	return h_speed;
}

int get_optimal_hismith_speed(speeds_data& all_speeds_data, int cur_h_speed, int cur_speed, double dpos, int dt)
{
	if (dt < g_min_dt_for_set_hismith_speed)
	{
		error_msg(QString("ERROR: got error in get_optimal_hismith_speed: dt(%1) < g_min_dt_for_set_hismith_speed(%2)").arg(dt).arg(g_min_dt_for_set_hismith_speed));
		return 0;
	}

	int h_speed = 0;
	double avg_req_speed = (dpos * 1000.0) / (double)dt;

	if (avg_req_speed > 0)
	{
		h_speed = 1;
		while (h_speed <= 100)
		{
			if (avg_req_speed <= all_speeds_data.speed_data_vector[h_speed - 1].total_average_speed)
			{
				break;
			}
			h_speed++;
		}

		if (h_speed > g_max_allowed_hismith_speed)
		{
			h_speed = g_max_allowed_hismith_speed;
		}
	}

	return h_speed;
}

// return value in range: target_pos + [-90;270)
double get_abs_to_target_pos(double cur_pos, double target_pos)
{
	double dif = (fmod(cur_pos, 360.0)) - (fmod(target_pos, 360.0));
	if (dif >= 270.0)
	{
		dif -= 360.0;
	}
	else if (dif < -90.0)
	{
		dif += 360.0;
	}
	return target_pos + dif;
}

double update_abs_pos(const double &cur_pos, const double &prev_pos, double &abs_cur_pos, cv::Mat& frame, double prev_speed)
{
	double dpos = 0.0;

	if (cur_pos < prev_pos)
	{
		if (cur_pos + 360.0 - prev_pos < 180.0)
		{
			dpos = cur_pos + 360.0 - prev_pos;
		}
		else if (prev_pos - cur_pos < 45.0)
		{
			dpos = -(prev_pos - cur_pos);
		}
		else
		{
			dpos = cur_pos + 360.0 - prev_pos;
		}
	}
	if (cur_pos > prev_pos)
	{
		if (cur_pos - prev_pos < 180.0)
		{
			dpos = cur_pos - prev_pos;
		}
		else if (prev_pos + 360.0 - cur_pos < 45.0)
		{
			dpos = -(prev_pos + 360.0 - cur_pos);
		}
		else
		{
			dpos = cur_pos - prev_pos;
		}
	}

	abs_cur_pos += dpos;

	return dpos;
}

//------------------------------------------

const int _tmp_prev_poss_max_N = 100;
__int64 _tmp_msec_video_prev_poss[_tmp_prev_poss_max_N];
double _tmp_abs_prev_poss[_tmp_prev_poss_max_N];
int _num_prev_poss = 0;

bool _tmp_start_check_abs_cur_pos = false;
double _tmp_prev_start_abs_cur_pos = 0.0;
LARGE_INTEGER _tmp_prev_start_time;

void shift_get_next_frame_and_cur_speed_data(double dpos)
{
	for (int i = 0; i < _num_prev_poss; i++)
	{
		_tmp_abs_prev_poss[i] += dpos;
	}
	_tmp_prev_start_abs_cur_pos += dpos;
}

bool get_next_frame_and_cur_speed(cv::VideoCapture& capture, cv::Mat& frame,
	double& abs_cur_pos, double& cur_pos, __int64& msec_video_cur_pos, double& cur_speed,
	__int64& msec_video_prev_pos, double& abs_prev_pos,
	bool show_results = false, cv::Mat* p_res_frame = NULL, cv::String title = cv::String(),
	QString add_data = QString(), bool stop_at_first_error = false, bool ignore_error = true)
{
	double prev_pos, dpos;
	bool res = false;

	prev_pos = cur_pos;

	LARGE_INTEGER start_time, cur_time, Frequency;
	int dt = 0;
	QueryPerformanceFrequency(&Frequency);
	QueryPerformanceCounter(&start_time);

	while (!res && dt < 1000)
	{
		get_new_camera_frame(capture, frame, msec_video_cur_pos);

		if (msec_video_prev_pos != -1)
		{
			msec_video_prev_pos = _tmp_msec_video_prev_poss[0];
			abs_prev_pos = _tmp_abs_prev_poss[0];
		}

		if (get_hismith_pos_by_image(frame, cur_pos, ignore_error, show_results, p_res_frame, &cur_speed, title, add_data))
		{
			dpos = update_abs_pos(cur_pos, prev_pos, abs_cur_pos, frame, cur_speed);

			if (msec_video_prev_pos != -1)
			{
				int dt = (int)(msec_video_cur_pos - msec_video_prev_pos);

				_tmp_msec_video_prev_poss[_num_prev_poss] = msec_video_cur_pos;
				_tmp_abs_prev_poss[_num_prev_poss] = abs_cur_pos;
				_num_prev_poss++;

				if (dt > 0)
				{
					cur_speed = (double)((abs_cur_pos - abs_prev_pos) * 1000.0) / (double)dt;
				}

				if (dt >= g_dt_for_get_cur_speed)
				{
					for (int i = 0; i < _num_prev_poss - 1; i++)
					{
						_tmp_msec_video_prev_poss[i] = _tmp_msec_video_prev_poss[i + 1];
						_tmp_abs_prev_poss[i] = _tmp_abs_prev_poss[i + 1];
					}
					_num_prev_poss--;
				}

				if (_num_prev_poss == _tmp_prev_poss_max_N)
				{
					for (int i = 0; i < _num_prev_poss - 1; i++)
					{
						_tmp_msec_video_prev_poss[i] = _tmp_msec_video_prev_poss[i + 1];
						_tmp_abs_prev_poss[i] = _tmp_abs_prev_poss[i + 1];
					}
					_num_prev_poss--;
				}
			}
			else
			{
				msec_video_prev_pos = msec_video_cur_pos;
				abs_prev_pos = abs_cur_pos;
				_num_prev_poss = 0;
				_tmp_start_check_abs_cur_pos = false;

				_tmp_msec_video_prev_poss[_num_prev_poss] = msec_video_cur_pos;
				_tmp_abs_prev_poss[_num_prev_poss] = abs_cur_pos;
				_num_prev_poss++;
			}

			res = true;
		}
		else
		{
			show_msg(QString("WARNING: Failed to get hismith position."), 2000, MessageType::Always, false, 0.1);
			QueryPerformanceCounter(&cur_time);
			dt = time_diff_in_milliseconds(cur_time, start_time, Frequency);
		}

		if (stop_at_first_error)
		{
			break;
		}
	}

	if (res)
	{
		if (_tmp_cur_hismith_speed_int >= g_hismith_speed_for_set_initial_pos)
		{
			if (_tmp_start_check_abs_cur_pos)
			{
				if (time_diff_in_milliseconds(start_time, _tmp_prev_start_time, Frequency) >= 2000)
				{
					if (std::abs(abs_cur_pos - _tmp_prev_start_abs_cur_pos) < 30)
					{
						error_msg(QString("ERROR: It looks that Hismith control has been lost.\n"
						"dpos for 2 second: %1 < 30 with speed: %2")
						.arg(std::abs(abs_cur_pos - _tmp_prev_start_abs_cur_pos))
						.arg(_tmp_cur_hismith_speed_int));
					}

					_tmp_prev_start_abs_cur_pos = abs_cur_pos;
					_tmp_prev_start_time = start_time;
				}
			}
			else
			{
				_tmp_start_check_abs_cur_pos = true;
				_tmp_prev_start_abs_cur_pos = abs_cur_pos;
				_tmp_prev_start_time = start_time;
			}
		}
		else
		{
			_tmp_start_check_abs_cur_pos = false;
		}
	}
	else
	{
		g_ccxlcx_lh_ratio = -1.0;
		g_max_ccxlcx_lh_ratio_prev_to_cur_dif = -1.0;
	}

	return res;
}

QByteArray get_vlc_reply(QNetworkAccessManager* manager, QNetworkRequest* req, QString ReqUrl)
{
	QByteArray reply_res;
	bool res = false;
	bool show_warning = true;

	while (!res && !g_stop_run)
	{
		req->setUrl(QUrl(ReqUrl));
		QNetworkReply* rep = manager->get(*req);


		QEventLoop loop;
		QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit);
		loop.exec();

		if (rep->isFinished() == true)
		{
			if (rep->error())
			{
				if (show_warning)
				{
					show_msg("Waiting for VLC is starded");
					set_hismith_speed(0.0);
					// event_pump_pause(1000);
					std::this_thread::sleep_for(std::chrono::milliseconds(1000));
					show_warning = false;
				}
			}
			else
			{
				reply_res = rep->readAll();
				res = true;
			}
		}

		delete rep;

		if (!res && !g_stop_run)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		}
	}

	return reply_res;
}

void make_vlc_status_request(QNetworkAccessManager *manager, QNetworkRequest* req, bool &is_paused, QString &video_filename, bool &is_vlc_time_in_milliseconds, int &video_pos, __int64 &vlc_sys_time, double& rate, QString command)
{
	bool res = false;
	video_pos = -1;
	vlc_sys_time = -1;
	is_paused = true;
	is_vlc_time_in_milliseconds = false;
	rate = 1;
	video_filename.clear();
	int length;
	double position;
	bool show_warning_vlc_is_not_started = true;
	bool show_warning_no_video_selected = true;
	QString sync_data;
	QString ReqUrl(g_vlc_url + ":" + QString::number(g_vlc_port) + "/requests/status.xml" + command);

	do
	{
		req->setUrl(QUrl(ReqUrl));
		QNetworkReply* rep = manager->get(*req);
		QByteArray reply_res;

		QEventLoop loop;
		QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit);
		int loop_res = loop.exec();

		if (rep->isFinished() == true)
		{
			if (rep->error())
			{
				if (show_warning_vlc_is_not_started)
				{
					show_msg("Can't get info from VLC: waiting for VLC is started or respond");
					show_warning_vlc_is_not_started = false;
					show_warning_no_video_selected = true;
				}
			}
			else
			{
				reply_res = rep->readAll();
				res = true;
			}
		}

		if (res)
		{
			QDomDocument doc("data");
			doc.setContent(reply_res);

			QDomElement docElem = doc.documentElement();

			bool got_sync_data = false;
			QDomNode n = docElem.firstChild();
			while (!n.isNull())
			{
				QDomElement e = n.toElement(); // try to convert the node to an element.
				if (!e.isNull())
				{
					QString tag_name = e.tagName();
					if (tag_name == "state")
					{
						is_paused = (e.text() == "paused") ? true : false;
					}
					else if (tag_name == "time")
					{
						video_pos = e.text().toInt();
					}
					else if (tag_name == "sync_data")
					{
						sync_data = e.text();
						got_sync_data = true;
					}
					else if (tag_name == "length")
					{
						length = e.text().toInt();
					}
					else if (tag_name == "position")
					{
						position = e.text().toDouble();
					}
					else if (tag_name == "rate")
					{
						rate = e.text().toDouble();
					}
					else if (tag_name == "information")
					{
						QDomNode in = e.firstChild();
						while (!in.isNull())
						{
							QDomElement ie = in.toElement(); // try to convert the node to an element.
							if (!ie.isNull())
							{
								QString itag_name = ie.tagName();

								if (ie.attribute("name") == "meta")
								{
									QDomNode mn = ie.firstChild();

									while (!mn.isNull())
									{
										if (!mn.isNull())
										{
											QDomElement me = mn.toElement();
											if (!me.isNull())
											{
												if (me.attribute("name") == "filename")
												{
													video_filename = me.text();
													video_filename = QUrl::fromPercentEncoding(video_filename.toUtf8());
													break;
												}
											}
										}

										mn = mn.nextSibling();
									}
								}
							}

							if (video_filename.size() > 0)
							{
								break;
							}

							in = in.nextSibling();
						}
					}

				}
				n = n.nextSibling();
			}

			if (video_filename.size() == 0)
			{
				if (show_warning_no_video_selected)
				{
					show_msg("Video file is not selected in playlist: waiting for video file selection");
					show_warning_no_video_selected = false;
					show_warning_vlc_is_not_started = true;
				}
				res = false;
			}
			else
			{
				if (!got_sync_data)
				{
					// in case of old VLC extended version with milliseconds support but without sync_data support
					if (video_pos < (int)((double)(length * 100) * position))
					{
						is_vlc_time_in_milliseconds = false;
						double video_pos_alt = length * position;

						if (video_pos_alt < video_pos + 1)
						{
							video_pos = max(video_pos * 1000, (int)(video_pos_alt * 1000.0));
						}
						else
						{
							video_pos *= 1000;
						}
					}
					else
					{
						is_vlc_time_in_milliseconds = true;
					}
				}
				else if (sync_data.size() == 0)
				{
					res = false;
					is_paused = true;
					is_vlc_time_in_milliseconds = true;
				}
				else
				{
					QRegularExpression re_sync_data("^video_time:(\\d+):sys_time:(\\d+):paused:(\\d+)$");
					QRegularExpressionMatch match;

					match = re_sync_data.match(sync_data);
					if (!match.hasMatch())
					{
						error_msg(QString("Got wrong sync_data format from VLC: %1").arg(sync_data));
					}
					else
					{
						video_pos = match.captured(1).toLongLong();
						vlc_sys_time = match.captured(2).toLongLong();
						is_paused = is_paused || (match.captured(3).toInt() == 1 ? true : false);
					}

					is_vlc_time_in_milliseconds = true;
				}
			}
		}

		delete rep;

		if (!res && !g_stop_run)
		{
			video_pos = -1;
			vlc_sys_time = -1;
			is_paused = true;
			is_vlc_time_in_milliseconds = false;
			video_filename.clear();
			if (hismith_is_connected())
				set_hismith_speed(0.0);
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		}
	} while (!res && !g_stop_run);
}

void make_rvp_status_request(QNetworkAccessManager* manager, QNetworkRequest* req, bool& is_paused, QString& video_filepath, int& video_pos, __int64& sys_time, double& rate)
{
	bool res = false;
	video_pos = -1;
	sys_time = -1;
	is_paused = true;
	rate = 1;
	video_filepath.clear();
	int length;
	double position;
	bool show_warning_rvp_is_not_started = true;
	bool show_warning_no_video_selected = true;
	QString sync_data;
	QString ReqUrl(g_rvp_url + ":" + QString::number(g_rvp_port) + "/variables.html");

	do
	{
		req->setUrl(QUrl(ReqUrl));
		QNetworkReply* rep = manager->get(*req);
		QString reply_res;

		QEventLoop loop;
		QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit);
		int loop_res = loop.exec();

		if (rep->isFinished() == true)
		{
			if (rep->error())
			{
				if (show_warning_rvp_is_not_started)
				{
					show_msg("", 0, MessageType::Clean);
					show_msg(
						"Can't get info from RVP:\n"
						"Waiting for RVP is started or 'Start timecode server' is activated in Settings", 10000);
					show_warning_rvp_is_not_started = false;
					show_warning_no_video_selected = true;
				}
			}
			else
			{
				reply_res = QString::fromUtf8(rep->readAll());
				res = true;
			}
		}

		if (res)
		{
		   /*
		   <p id="file">%file_name%</p>
		   <p id="filepatharg">...</p>
		   <p id="filepath">%file_path%</p>
		   <p id="filedir">...</p>
		   <p id="state">1</p>
		   <p id="position">%number%</p>
		   <p id="duration">%number%</p>
		   <p id="volumelevel">5</p>
		   <p id="playbackrate">1</p>
		   <p id="sys_time_in_ms">1786268575722</p>
		   */

			QRegularExpression regex(R"(<p\s+id=\"([^\">]+)\">([\s\S]*?)<\/p>)", QRegularExpression::DotMatchesEverythingOption);
			QRegularExpressionMatchIterator it = regex.globalMatch(reply_res);

			int found = 0;
			while (it.hasNext()) {
				QRegularExpressionMatch match = it.next();
				QString key = match.captured(1).toLower();
				QString value = match.captured(2).trimmed();

				if (key == "filepath")
				{
					video_filepath = QDir::toNativeSeparators(value);
					found++;
				}
				else if (key == "state")
				{
					int state = value.toInt();
					if (state != 1)
					{
						is_paused = false;
					}
					found++;
				}
				else if (key == "position")
				{
					video_pos = value.toInt();
					found++;
				}
				else if (key == "playbackrate")
				{
					rate = value.toDouble();
					found++;
				}
				else if (key == "sys_time_in_ms")
				{
					sys_time = value.toLongLong();
				}
			}

			if (found != 4)
			{
				res = false;
			}

			if (res)
			{
				if (video_filepath.length() == 0)
				{
					if (show_warning_no_video_selected)
					{
						show_msg("Video file is not opened");
						show_warning_no_video_selected = false;
						show_warning_rvp_is_not_started = true;
					}
					res = false;
				}
			}
		}

		delete rep;

		if (!res && !g_stop_run)
		{
			video_pos = -1;
			sys_time = -1;
			is_paused = true;
			video_filepath.clear();
			if (hismith_is_connected())
				set_hismith_speed(0.0);
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		}
	} while (!res && !g_stop_run);
}

void make_rvp_command(QNetworkAccessManager* manager, VideoPlayerCommand command)
{
	QString ReqUrl(g_rvp_url + ":" + QString::number(g_rvp_port) + "/command.html");
	QNetworkRequest request;

	request.setUrl(QUrl(ReqUrl));

	request.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");

	QByteArray postData;

	if (command == VideoPlayerCommand::Pause)
	{
		postData.append("wm_command=888");
	}
	else
	{
		return;
	}

	QNetworkReply* rep = manager->post(request, postData);
	QString reply_res;

	QEventLoop loop;
	QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit);
	int loop_res = loop.exec();

	delete rep;

	/*if (!rep->isFinished())
	{
		error_msg("ERROR: failed to make make_rvp_command");
	}*/
}

void make_here_sphere_status_request(HereSphereSync* hs, bool& is_paused, QString& video_filepath, int& video_pos, __int64& sys_time, double& rate)
{
	bool res = false;
	bool show_warning_here_sphere_is_not_started = true;
	bool show_warning_no_video_selected = true;
	int dt = 0;
	PlayerData data;

	video_pos = -1;
	sys_time = -1;
	is_paused = true;
	rate = 1.0;
	video_filepath.clear();

	do
	{
		hs->getLatestData(data);

		if (!data.gotData)
		{
			if (show_warning_here_sphere_is_not_started && (dt >= 2000))
			{
				show_msg(
					"Unable to receive information from Here Sphere for the last 2 seconds:\n"
					"Waiting for Here Sphere to start sending data.");
				show_warning_here_sphere_is_not_started = false;
				show_warning_no_video_selected = true;
			}
		}
		else
		{
			if (data.videoFilePath.size() == 0)
			{
				if (show_warning_no_video_selected)
				{
					show_msg("Video file is not selected: waiting for video file selection");
					show_warning_no_video_selected = false;
					show_warning_here_sphere_is_not_started = true;
				}
			}
			else
			{
				video_filepath = QDir::toNativeSeparators(data.videoFilePath);
				is_paused = data.isPaused;
				rate = data.videoRate;

				if (is_paused)
				{
					video_pos = (data.videoPos * 1000.0);
				}
				else
				{
					LARGE_INTEGER cur_time, Frequency;
					QueryPerformanceFrequency(&Frequency);
					QueryPerformanceCounter(&cur_time);
					video_pos = (data.videoPos * 1000.0) + ((double)time_diff_in_milliseconds(cur_time, data.cur_time, Frequency) * rate);
				}

				res = true;
			}
		}

		if (!res && !g_stop_run)
		{
			video_pos = -1;
			is_paused = true;
			rate = 1;
			video_filepath.clear();
			if (hismith_is_connected())
				set_hismith_speed(0.0);

			QThread::msleep(500);
			dt += 500;
		}
	} while (!res && !g_stop_run);
}

void get_cur_video_pos(const VideoPlayerStatus& st, LARGE_INTEGER &cur_time, int &cur_video_pos, bool show_waring = true)
{
	if (!st.is_paused)
	{
		if (st.sys_time > 0) // VideoPlayerTypes::VLC custom | VideoPlayerTypes::RVP
		{
			struct _timeb timebuffer;
			_ftime(&timebuffer);
			QueryPerformanceCounter(&cur_time);
			__int64 cur_sys_time = (((__int64)timebuffer.time) * 1000) + timebuffer.millitm;
			__int64 d_time = cur_sys_time - st.sys_time;

			if (d_time < 0)
			{
				error_msg(QString("ERROR: video_player_sys_time (%1) > cur_sys_time (%2)")
					.arg(st.sys_time)
					.arg(cur_sys_time));
			}
			else if (d_time > 2000)
			{
				g_video_freezed = true;
				if (show_waring)
				{
					show_msg(QString("ERROR: video freezed on %1 seconds").arg((double)d_time / 1000.0), 5000, MessageType::Always);
				}
			}
			else
			{
				g_video_freezed = false;
			}

			cur_video_pos = st.video_pos + (int)((double)d_time * st.rate);
		}
		else // VideoPlayerTypes::HereSphere
		{
			LARGE_INTEGER Frequency;
			QueryPerformanceFrequency(&Frequency);
			QueryPerformanceCounter(&cur_time);
			__int64 d_time = time_diff_in_milliseconds(cur_time, g_video_player_status.poll_time, Frequency);

			if (d_time < 0)
			{
				error_msg(QString("ERROR: g_video_player_status.poll_time > cur_time"));
			}
			else if (d_time > 2000)
			{
				g_video_freezed = true;
				if (show_waring)
				{
					show_msg(QString("ERROR: video freezed on %1 seconds").arg((double)d_time / 1000.0), 5000, MessageType::Always);
				}
			}
			else
			{
				g_video_freezed = false;
			}

			cur_video_pos = st.video_pos + (int)((double)d_time * st.rate);
		}
	}
	else
	{
		cur_video_pos = st.video_pos;
		QueryPerformanceCounter(&cur_time);
	}
}

//---------------------------------------------------------------
// NOTE: QT Doesn't allow to create GUI in a non-main GUI thread
// like QMessageBox for example, so using Win API
//---------------------------------------------------------------
bool  _tmp_always;
QString  _tmp_msg_always;
QString  _tmp_msg;
int  _tmp_timeout;
const wchar_t _tmp_CLASS_NAME[] = L"MSG Window Class";
std::mutex _tmp_create_msg_mutex;
std::condition_variable _tmp_create_msg_cvar;
HWND _tmp_hwnd = NULL;
std::thread* _tmp_p_msg_thr = NULL;
bool _tmp_stop_msg = false;
bool _tmp_drow_modify_funscript_functions = true;
double _tmp_wnd_y_offset_from_top = 0.5;
std::mutex _msg_mutex;

LRESULT CALLBACK WndProc(HWND hwnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	switch (Msg)
	{
	case WM_CLOSE:
		DestroyWindow(hwnd);
		break;
	case WM_DESTROY:
		PostQuitMessage(WM_QUIT);
		break;
	case WM_PAINT:
	{
		PAINTSTRUCT ps;
		HDC         hdc;
		RECT        rc, rw, rt;
		hdc = BeginPaint(hwnd, &ps);

		GetClientRect(hwnd, &rc);
		GetWindowRect(hwnd, &rw);

		SetTextColor(hdc, 0);
		SetBkMode(hdc, TRANSPARENT);

		//--------------

		HFONT hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
		LOGFONT logfont;
		GetObject(hFont, sizeof(LOGFONT), &logfont);

		int dpi = GetDeviceCaps(hdc, LOGPIXELSY);

		// Scale the font(s)
		constexpr UINT font_size{ 12 };
		logfont.lfHeight = -((font_size * dpi) / 72);

		HFONT hNewFont = CreateFontIndirect(&logfont);
		HFONT hOldFont = (HFONT)SelectObject(hdc, hNewFont);

		SIZE total_text_size {0, 0}, text_size;
		QStringList lines = _tmp_msg.split(QChar('\n'));
		for (QString& line : lines)
		{
			GetTextExtentPoint32(hdc, line.toStdWString().c_str(), wcslen(line.toStdWString().c_str()), &text_size);

			total_text_size.cx = max(text_size.cx, total_text_size.cx);
			total_text_size.cy += text_size.cy + 10;
		}

		int draw_h = 100;
		std::vector<std::vector<QPair<double, double>>> modify_funscript_move_functions;
		std::vector<QPair<QPair<int, int>, std::vector<QPair<std::vector<int>, std::vector<int>>>>> modify_funscript_move_in_out_functions;

		if (_tmp_drow_modify_funscript_functions)
		{
			if (get_modify_funscript_move_in_out_functions(modify_funscript_move_functions, modify_funscript_move_in_out_functions))
			{
				total_text_size.cy += modify_funscript_move_in_out_functions.size() * (draw_h + 10);

				for (int move_in_out_id = 0; move_in_out_id < modify_funscript_move_in_out_functions.size(); move_in_out_id++)
				{
					total_text_size.cx = max(total_text_size.cx, (20 * (modify_funscript_move_in_out_functions[move_in_out_id].second.size() - 1)) +
						(draw_h * 2 * modify_funscript_move_in_out_functions[move_in_out_id].second.size()));
				}
			}
			else
			{
				_tmp_drow_modify_funscript_functions = false;
			}
		}

		int screen_w = GetSystemMetrics(SM_CXSCREEN);
		int screen_h = GetSystemMetrics(SM_CYSCREEN);

		SetWindowPos(hwnd, NULL, (screen_w - (total_text_size.cx + 20))/2,
			max((int)((double)screen_h * _tmp_wnd_y_offset_from_top) - (total_text_size.cy + 10)/2, 0),
			total_text_size.cx + 20, total_text_size.cy + 10, SWP_NOREDRAW);
		GetClientRect(hwnd, &rc);

		HBRUSH brush;
		int thickness = 2;

		brush = CreateSolidBrush(RGB(0, 0, 0));
		FrameRect(hdc, &rc, brush);
		DeleteObject(brush);

		rc.left += thickness;
		rc.top += thickness;
		rc.right -= thickness;
		rc.bottom -= thickness;
		brush = CreateSolidBrush(RGB(255, 222, 108));
		FillRect(hdc, &rc, brush);
		DeleteObject(brush);

		rt.left = 0;
		rt.right = total_text_size.cx + 20;
		rt.top = 0;
		for (QString& line : lines)
		{
			GetTextExtentPoint32(hdc, line.toStdWString().c_str(), wcslen(line.toStdWString().c_str()), &text_size);
			rt.top += 10;
			rt.bottom = rt.top + text_size.cy;
			DrawText(hdc, line.toStdWString().c_str(), -1, &rt, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
			rt.top = rt.bottom;
		}

		int bottom = rt.bottom + 10;

		if (_tmp_drow_modify_funscript_functions)
		{
			Graphics graphics(hdc);
			Pen      pen(Color(255, 0, 0, 0), 5.0);

			for (int move_in_out_id = 0; move_in_out_id < modify_funscript_move_in_out_functions.size(); move_in_out_id++)
			{
				int left = ( (total_text_size.cx + 20) -
					(20 * (modify_funscript_move_in_out_functions[move_in_out_id].second.size() - 1)) -
					(draw_h * 2 * modify_funscript_move_in_out_functions[move_in_out_id].second.size()) ) / 2;

				for (int variants_pair_id = 0; variants_pair_id < modify_funscript_move_in_out_functions[move_in_out_id].second.size(); variants_pair_id++)
				{
					std::vector<int> variant_ids;

					if (modify_funscript_move_in_out_functions[move_in_out_id].second[variants_pair_id].first.size() == 1)
					{
						variant_ids.push_back(modify_funscript_move_in_out_functions[move_in_out_id].second[variants_pair_id].first[0]);
					}
					else
					{
						variant_ids.push_back(-1); // random
					}

					if (modify_funscript_move_in_out_functions[move_in_out_id].second[variants_pair_id].second.size() == 1)
					{
						variant_ids.push_back(modify_funscript_move_in_out_functions[move_in_out_id].second[variants_pair_id].second[0]);
					}
					else
					{
						variant_ids.push_back(-1); // random
					}

					for (int direction_id = 0; direction_id < 2; direction_id++)
					{
						int variant_id = variant_ids[direction_id];

						if (variant_id == -1) // random
						{
							if (direction_id == 0)
							{
								rt.left = left;
								rt.right = left + draw_h;
								rt.top = bottom;
								rt.bottom = bottom + draw_h;
							}
							else
							{
								rt.left = left + draw_h;
								rt.right = left + (draw_h * 2);
								rt.top = bottom;
								rt.bottom = bottom + draw_h;
							}
							DrawText(hdc, L"RND", -1, &rt, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
						}
						else
						{
							std::vector<QPair<double, double>> modify_funscript_move_function = modify_funscript_move_functions[variant_id];

							int ddt, ddmove, ddt_prev = 0;

							modify_funscript_move_function.insert(modify_funscript_move_function.begin(), QPair<double, double>(0.0, 0.0));
							modify_funscript_move_function.push_back(QPair<double, double>(1.0, 1.0));
							for (int mov_id = 1; mov_id < modify_funscript_move_function.size(); mov_id++)
							{
								int ddt1, ddmove1, ddt2, ddmove2;
								int x1, y1, x2, y2;

								ddt1 = (int)((double)draw_h * modify_funscript_move_function[mov_id - 1].first);
								ddmove1 = (int)((double)draw_h * modify_funscript_move_function[mov_id - 1].second);

								ddt2 = (int)((double)draw_h * modify_funscript_move_function[mov_id].first);
								ddmove2 = (int)((double)draw_h * modify_funscript_move_function[mov_id].second);

								if (direction_id == 0)
								{
									x1 = left + ddt1;
									x2 = left + ddt2;
									y1 = bottom + draw_h - ddmove1;
									y2 = bottom + draw_h - ddmove2;
								}
								else
								{
									x1 = left + draw_h + ddt1;
									x2 = left + draw_h + ddt2;

									y1 = bottom + ddmove1;
									y2 = bottom + ddmove2;
								}

								graphics.DrawLine(&pen, x1, y1, x2, y2);
							}
						}
					}

					left += (draw_h * 2) + 20;
				}

				bottom += draw_h + 10;
			}
		}

		// Always select the old font back into the DC
		SelectObject(hdc, hOldFont);
		DeleteObject(hNewFont);

		EndPaint(hwnd, &ps);
		break;
	}
	break;
	default:
		return DefWindowProc(hwnd, Msg, wParam, lParam);
	}
	return 0;
}

// NOT: if message is always (always == true):
// then this message will replace all previous messages (no matter always or not)
// and only last next new message which is not "always" will be accumulated with it
void show_msg(QString msg, int timeout, MessageType msg_type, bool drow_modify_funscript_functions, double msg_wnd_y_offset_from_top)
{
	std::lock_guard lk(_msg_mutex);

	if (msg_type == MessageType::Clean)
	{
		_tmp_msg_always.clear();
		_tmp_always = false;
	}
	else if (msg_type == MessageType::Always)
	{
		if (_tmp_hwnd && _tmp_always)
		{
			if (_tmp_msg_always != msg)
			{
				msg = _tmp_msg_always + QString("\n") + msg;
			}
		}
		_tmp_msg_always = msg;
		_tmp_always = false;
	}

	if (_tmp_p_msg_thr)
	{
		if (_tmp_hwnd)
		{
			if (_tmp_always)
			{
				msg = _tmp_msg_always + QString("\n") + msg;
				msg_type = MessageType::Always;
				drow_modify_funscript_functions = drow_modify_funscript_functions || _tmp_drow_modify_funscript_functions;

				if (timeout < _tmp_timeout)
				{
					timeout = _tmp_timeout;
				}
			}
			_tmp_stop_msg = true;
			SendMessage(_tmp_hwnd, WM_CLOSE, 0, 0);
		}
		_tmp_p_msg_thr->join();
		delete _tmp_p_msg_thr;
		_tmp_p_msg_thr = NULL;
		_tmp_stop_msg = false;
	}

	_tmp_msg = msg;
	_tmp_always = (msg_type == MessageType::Always) ? true : false;
	_tmp_timeout = timeout;
	_tmp_drow_modify_funscript_functions = drow_modify_funscript_functions;
	_tmp_wnd_y_offset_from_top = msg_wnd_y_offset_from_top;

	if (timeout > 0)
	{
		std::unique_lock lk(_tmp_create_msg_mutex);
		g_msg_created = false;

		_tmp_p_msg_thr = new std::thread([msg, timeout] {
			HINSTANCE hInstance = (HINSTANCE)::GetModuleHandle(NULL);
			WNDCLASSEX wx = {};
			wx.cbSize = sizeof(WNDCLASSEX);
			wx.lpfnWndProc = WndProc;
			wx.hInstance = hInstance;
			wx.lpszClassName = _tmp_CLASS_NAME;
			if (RegisterClassEx(&wx))
			{
				_tmp_hwnd = CreateWindowEx(WS_EX_TOPMOST | WS_EX_NOACTIVATE,
					_tmp_CLASS_NAME,
					L"Window Title",
					WS_OVERLAPPEDWINDOW,
					0,
					0,
					100,
					50,
					NULL,
					NULL,
					hInstance,
					NULL);

				if (_tmp_hwnd)
				{
					LONG lStyle = GetWindowLong(_tmp_hwnd, GWL_STYLE);
					lStyle &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU);
					SetWindowLong(_tmp_hwnd, GWL_STYLE, lStyle);

					ShowWindow(_tmp_hwnd, SW_SHOWNOACTIVATE);

					LARGE_INTEGER start_time, cur_time, Frequency;
					QueryPerformanceFrequency(&Frequency);

					QueryPerformanceCounter(&start_time);
					int dt = timeout;

					g_msg_created = true;
					_tmp_create_msg_cvar.notify_all();

					while (!_tmp_stop_msg && dt > 0)
					{
						if (MsgWaitForMultipleObjects(0, NULL, FALSE, dt, QS_ALLINPUT) == WAIT_OBJECT_0)
						{
							MSG msg;
							while (!_tmp_stop_msg && PeekMessage(&msg, 0, 0, 0, PM_REMOVE))
							{
								TranslateMessage(&msg);
								DispatchMessage(&msg);
							}
						}
						QueryPerformanceCounter(&cur_time);
						dt = timeout - (int)(time_diff_in_milliseconds(cur_time, start_time, Frequency));
					}

					DestroyWindow(_tmp_hwnd);
					_tmp_hwnd = NULL;
				}
				else
				{
					g_msg_created = true;
					_tmp_create_msg_cvar.notify_all();
				}

				UnregisterClass(_tmp_CLASS_NAME, hInstance);
			}
			else
			{
				g_msg_created = true;
				_tmp_create_msg_cvar.notify_all();
			}
			});

		_tmp_create_msg_cvar.wait(lk, [] { return g_msg_created.load(); });
		int j = 5;
	}
}

//---------------------------------------------------------------

void save_results_file_data(QString results_file_path, QString results_file_data)
{
	QFile file(results_file_path);
	if (file.open(QFile::Append | QFile::Text))
	{
		QTextStream ts(&file);
		ts << results_file_data << "\n";
		file.flush();
		file.close();
	}
}

//---------------------------------------------------------------

QString get_time_to_cur_actions_end()
{
	QString str = "unknown";
	if (g_video_cur_actions_end_time >= 0)
	{
		int dt = (double)(g_video_cur_actions_end_time - g_actual_video_pos) / g_video_player_status.rate;
		int min, sec;
		sec = (int)(dt / 1000);
		min = sec / 60;
		sec = sec % 60;
		str = QString("%1:%2")
			.arg(min)
			.arg(sec, 2, 10, QChar('0'));
	}
	return str;
}

//---------------------------------------------------------------

QString get_add_msg_data()
{
    auto t = std::time(nullptr);
    auto tm = *std::localtime(&t);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%H:%M:%S");
    QString time_str = oss.str().c_str();
	double abs_cur_pos, cur_pos;
	__int64 msec_video_cur_pos;
	cv::Mat frame;
	bool get_res;

	if (g_initial_start)
	{
		return "";
	}

	QString device_specific_msg;

	if (g_runing_funscript_hismith)
	{
		device_specific_msg = QString("\nDiff start hismith pos: %1°").arg((int)g_d_from_search_start_pos);
	}
	else if (g_funscript_fredorch)
	{
		device_specific_msg = QString("\nMax device pos: %1, Zero pos offset: %2mm")
			.arg(g_max_device_pos)
			.arg(g_zero_pos_mm);
	}

    QString add_msg_data = QString(
        "Current time: %1 (hour:min:sec)\n"
		"Current video actions will end in: %2 (min:sec)\n"
        "Video speed rate: %3\n"
		"Funscript time shift ms:%4%5"
        )
        .arg(time_str)
        .arg(get_time_to_cur_actions_end())
        .arg(g_video_player_status.rate)
		.arg(g_funscript_time_shift_ms)
		.arg(device_specific_msg)
		;
    if (g_modify_funscript)
    {
        add_msg_data += QString("\nUse Modify Funscript Functions variant %1/%2 : %3")
			.arg(g_functions_move_in_out_variant)
			.arg(g_pW->ui->functionsMoveInOutVariants->count())
			.arg(g_pW->ui->functionsMoveInOutVariants->itemText(g_functions_move_in_out_variant - 1));
    }
    else
    {
        add_msg_data += QString("\nUse Modify Funscript Functions: Off");
    }

    return add_msg_data;
}

//---------------------------------------------------------------

void show_cur_execution_status(QString base_msg = "", int timeout = 5000)
{
	std::lock_guard lk(g_update_mutex);
	show_msg(base_msg + get_add_msg_data(), timeout, MessageType::Always, g_modify_funscript);
	g_update = false;
	g_update_cvar.notify_all();
}

//---------------------------------------------------------------

class HardwareException : public std::runtime_error {
public:
	DWORD code;
	std::string trace_string;

	HardwareException(DWORD exception_code)
		: std::runtime_error("Hardware Exception"), code(exception_code)
	{
		// Automatically captures the full backtrace with resolved symbols (requires .pdb)
		// std::to_string formats it into a clean, human-readable multiline string
		trace_string = std::to_string(std::stacktrace::current());
	}

	QString toQString() const {
		QString error_name;
		switch (code) {
		case STATUS_INTEGER_DIVIDE_BY_ZERO:
			error_name = "Integer Divide by Zero";
			break;
		case STATUS_FLOAT_DIVIDE_BY_ZERO:
			error_name = "Float Divide by Zero";
			break;
		case EXCEPTION_ACCESS_VIOLATION:
			error_name = "Access Violation";
			break;
		case EXCEPTION_STACK_OVERFLOW:
			error_name = "Stack Overflow";
			break;
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
			error_name = "Array Bounds Exceeded";
			break;
		case EXCEPTION_ILLEGAL_INSTRUCTION:
			error_name = "Illegal Instruction";
			break;
		case STATUS_DATATYPE_MISALIGNMENT:
			error_name = "Datatype Misalignment";
			break;
		default:
			error_name = QString("Unknown Hardware Exception (Code: 0x%1)").arg(code, 0, 16).toUpper();
			break;
		}

		return QString("Hardware Exception: %1\nStack Trace:\n%2")
			.arg(error_name)
			.arg(QString::fromStdString(trace_string));
	}
};

//---------------------------------------------------------------

void trans_func(unsigned int u, _EXCEPTION_POINTERS* pExp)
{
	throw HardwareException(u);
}

//---------------------------------------------------------------

class ExceptionTraceManager {
public:
	// Thread-safe storage for the last C++ Exception trace
	static inline thread_local std::string last_cpp_trace = "No trace captured";

	// VEH handler
	static LONG NTAPI VehHandler(PEXCEPTION_POINTERS exceptionInfo) {
		// Code 0xE06D7363 is the magic code for all C++ Exceptions in MSVC
		if (exceptionInfo->ExceptionRecord->ExceptionCode == 0xE06D7363) {
			// Save the stack immediately upon throw
			last_cpp_trace = std::to_string(std::stacktrace::current());
		}
		return EXCEPTION_CONTINUE_SEARCH; // Pass the exception further into the try-catch
	}
};

//---------------------------------------------------------------

// Applies the per-playertype request settings (auth header + timeout)
// to a stack-local QNetworkRequest.  Called once per fetch from
// make_video_player_status() and once at status_loop() start.
static void configure_video_player_request(QNetworkRequest& req)
{
	if (g_video_player_type != VideoPlayerTypes::VLC)
		return;

	QString concatenated = ":" + g_vlc_password; //username:password
	QByteArray data = concatenated.toLocal8Bit().toBase64();
	QString headerData = "Basic " + data;
	req.setRawHeader("Authorization", headerData.toLocal8Bit());
	req.setTransferTimeout(1000);
}

//---------------------------------------------------------------

void ThreadedPlayerStatus::connect_to_player()
{
	stop();
	disconnect_from_player();

	g_video_player_type = VideoPlayerTypesUtils::from_string(g_pW->ui->videoPlayerType->currentText());

	show_msg(QString("Connecting to \"%1\" video player...").arg(VideoPlayerTypesUtils::to_string(g_video_player_type)), 5000, MessageType::Clean);

	if (g_video_player_type == VideoPlayerTypes::VLC)
	{
		m_p_nma = new QNetworkAccessManager();
		m_p_req = new QNetworkRequest();
		configure_video_player_request(*m_p_req);
	}
	else if (g_video_player_type == VideoPlayerTypes::RVP)
	{
		m_p_nma = new QNetworkAccessManager();
		m_p_req = new QNetworkRequest();
		configure_video_player_request(*m_p_req);
		g_is_video_player_time_in_milliseconds = true;
	}
	else if (g_video_player_type == VideoPlayerTypes::HereSphere)
	{
		g_is_video_player_time_in_milliseconds = true;
		m_heresphere = new HereSphereSync();
		m_heresphere->start(g_HereSphere_ip_address, g_HereSphere_port);
		m_player_connected = true;
	}
}

//---------------------------------------------------------------

void ThreadedPlayerStatus::disconnect_from_player()
{
	if (m_p_req)
	{
		delete m_p_req;
		m_p_req = nullptr;
	}

	if (m_p_nma)
	{
		delete m_p_nma;
		m_p_nma = nullptr;
	}

	if (m_heresphere)
	{
		m_heresphere->stop();
		delete m_heresphere;
		m_heresphere = nullptr;
		m_player_connected = false;
	}
}

//---------------------------------------------------------------

VideoPlayerStatus ThreadedPlayerStatus::do_fetch(QNetworkAccessManager* nma, QNetworkRequest* req, VideoPlayerCommand command) const
{
	VideoPlayerStatus result;

	if (g_video_player_type == VideoPlayerTypes::VLC)
	{
		static QString _tmp_video_filename;
		static QString _tmp_video_filepath;

		QString vlc_command;
		QString video_filename;

		if (command == VideoPlayerCommand::Pause)
		{
			vlc_command = QString("?command=pl_pause");
		}

		make_vlc_status_request(nma, req, result.is_paused, video_filename, g_is_video_player_time_in_milliseconds, result.video_pos, result.sys_time, result.rate, vlc_command);
		result.video_filepath = video_filename;

		if (video_filename != _tmp_video_filename)
		{
			_tmp_video_filename = video_filename;
			_tmp_video_filepath.clear();

			QByteArray vlc_reply = get_vlc_reply(nma, req, g_vlc_url + ":" + QString::number(g_vlc_port) + "/requests/playlist.xml");
			QDomDocument doc("data");
			doc.setContent(vlc_reply);
			QDomElement docElem = doc.documentElement();
			QDomNode n = docElem.firstChild().firstChild();
			QString uri, current;
			while (!n.isNull()) {
				QDomElement e = n.toElement();
				if (!e.isNull()) {
					QString tag_name = e.tagName();
					if (tag_name == "leaf")
					{
						uri = e.attribute("uri");
						current = e.attribute("current");

						if (current == "current")
						{
							_tmp_video_filepath = QDir::toNativeSeparators(QUrl(uri).toLocalFile());
							break;
						}
					}
				}
				n = n.nextSibling();
			}

			if (_tmp_video_filepath.length() == 0)
			{
				error_msg(QString("ERROR: Failed to get full video file path for video with name: %1").arg(video_filename));
			}

			result.video_filepath = _tmp_video_filepath;
		}
		else
		{
			result.video_filepath = _tmp_video_filepath;
		}
	}
	else if (g_video_player_type == VideoPlayerTypes::RVP)
	{
		make_rvp_status_request(nma, req, result.is_paused, result.video_filepath, result.video_pos, result.sys_time, result.rate);

		if (command != VideoPlayerCommand::None)
		{
			make_rvp_command(nma, VideoPlayerCommand::Pause);
		}
	}
	else if (g_video_player_type == VideoPlayerTypes::HereSphere)
	{
		make_here_sphere_status_request(m_heresphere, result.is_paused, result.video_filepath, result.video_pos, result.sys_time, result.rate);

		if (command == VideoPlayerCommand::Pause)
		{
			if (m_heresphere) m_heresphere->setPlaying(false);
		}
	}

	if (result.video_filepath.size() > 0 && result.rate <= 0)
	{
		error_msg(QString("ERROR: playbackrate (%1) <= 0 according %2")
			.arg(result.rate)
			.arg(VideoPlayerTypesUtils::to_string(g_video_player_type)));
	}

	result.is_valid = true;
	return result;
}

//---------------------------------------------------------------

void ThreadedPlayerStatus::start(VideoPlayerStatus& initial_state, unsigned int poll_interval_ms)
{
	stop();

	if (poll_interval_ms > 0)
	{
		m_poll_interval_ms = poll_interval_ms;
	}

	if (initial_state.is_valid)
	{
		m_cached_state = initial_state;
	}
	else
	{
		try
		{
			m_cached_state = do_fetch(m_p_nma, m_p_req, VideoPlayerCommand::None);
			QueryPerformanceCounter(&m_cached_state.poll_time);
			initial_state = m_cached_state;
		}
		catch (...)
		{
			m_cached_state = VideoPlayerStatus();
			QueryPerformanceCounter(&m_cached_state.poll_time);
			initial_state = m_cached_state;
		}
	}

	m_stop_requested = false;
	m_is_running = true;
	m_worker_thread = std::thread(&ThreadedPlayerStatus::status_loop, this);
}

void ThreadedPlayerStatus::stop()
{
	if (m_is_running)
	{
		{
			std::lock_guard<std::mutex> lk(m_stop_mutex);
			m_stop_requested = true;
		}
		m_stop_cv.notify_all();
		m_is_running = false;

		if (m_worker_thread.joinable())
		{
			m_worker_thread.join();
		}
	}
}

VideoPlayerStatus ThreadedPlayerStatus::make_video_player_status(VideoPlayerCommand command)
{
	VideoPlayerStatus state;

	try
	{
		std::lock_guard<std::mutex> lk(m_make_mutex);
		state = do_fetch(m_p_nma, m_p_req, command);
		QueryPerformanceCounter(&state.poll_time);
	}
	catch (...)
	{
		state = VideoPlayerStatus();
		QueryPerformanceCounter(&state.poll_time);
	}

	{
		std::lock_guard<std::mutex> lk(m_state_mutex);
		m_cached_state = state;
		return m_cached_state;
	}
}

VideoPlayerStatus ThreadedPlayerStatus::getLatestState() const
{
	std::lock_guard<std::mutex> lk(m_state_mutex);
	return m_cached_state;
}

void ThreadedPlayerStatus::status_loop()
{
	// P-core pin (T3, see ThreadAffinity.h). The HTTP poller runs
	// QNetworkAccessManager, and on hybrid CPUs a mid-request migration
	// onto an E-core produces visible 1-frame stutters in the
	// "Test Performance" statistics.
	::ThreadAffinity::pinCurrentThread(/*idx=*/3, ::ThreadAffinity::kTagThreadedPlayer);

	QNetworkAccessManager nma;
	QNetworkRequest       req;
	configure_video_player_request(req);

	while (!m_stop_requested)
	{
		VideoPlayerStatus state;

		try
		{
			std::lock_guard<std::mutex> lk(m_make_mutex);
			state = do_fetch(&nma, &req, VideoPlayerCommand::None);
			QueryPerformanceCounter(&state.poll_time);
		}
		catch (...)
		{
			state = VideoPlayerStatus();
			QueryPerformanceCounter(&state.poll_time);
		}

		{
			std::lock_guard<std::mutex> lk(m_state_mutex);
			m_cached_state = state;
		}

		{
			std::unique_lock<std::mutex> lock(m_stop_mutex);
			m_stop_cv.wait_for(lock, std::chrono::milliseconds(m_poll_interval_ms), [this] {
				return m_stop_requested.load();
			});
		}
	}
}

//---------------------------------------------------------------

void update_start_video_pos(int &start_video_pos, int &cur_video_pos, LARGE_INTEGER &cur_time, const LARGE_INTEGER &start_time, const LARGE_INTEGER & Frequency, QString &log_data)
{
	get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
	g_actual_video_pos = cur_video_pos;

	if (g_video_player_status.is_paused)
	{
		return;
	}

	if (g_is_video_player_time_in_milliseconds)
	{
		int new_start_video_pos = cur_video_pos - (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate);
		int start_video_pos_dif = new_start_video_pos - start_video_pos;

		if (g_video_player_type == VideoPlayerTypes::VLC)
		{
			start_video_pos = new_start_video_pos;
			log_data += QString("\n\tupdate_start_video_pos: start_video_pos_dif:%1 new_start_video_pos:%2").arg(start_video_pos_dif).arg(new_start_video_pos);
		}
		else
		{
			if ((start_video_pos_dif > 0) || (start_video_pos_dif <= -50))
			{
				start_video_pos = new_start_video_pos;
				log_data += QString("\n\tupdate_start_video_pos: start_video_pos_dif:%1 new_start_video_pos:%2").arg(start_video_pos_dif).arg(new_start_video_pos);
			}
			else
			{
				log_data += QString("\n\tupdate_start_video_pos: start_video_pos_dif:%1 is not > 0 or <= -50, keep start_video_pos the same").arg(start_video_pos_dif);
			}
		}
	}
};

//---------------------------------------------------------------

bool is_fredorch_position_stalled(double cur_pos, __int64 time_ms, bool initialized)
{
	static double anchor_pos = 0.0;
	static __int64 anchor_time_ms = 0;
	static double min_pos = 0;
	static double max_pos = 0;

	if (!initialized)
	{
		min_pos = cur_pos;
		max_pos = cur_pos;
		anchor_pos = cur_pos;
		anchor_time_ms = time_ms;
		initialized = true;
		return false;
	}

	if (cur_pos > max_pos)
	{
		max_pos = cur_pos;
	}
	else if (cur_pos < min_pos)
	{
		min_pos = cur_pos;
	}

	if (std::abs(cur_pos - anchor_pos) >= g_stalled_noise_threshold)
	{
		anchor_pos = cur_pos;
		anchor_time_ms = time_ms;
		return false;
	}

	return ( ((time_ms - anchor_time_ms) >= g_stalled_max_dtime_ms) ||
			(((time_ms - anchor_time_ms) >= g_stalled_min_dtime_ms) && (std::abs(max_pos - min_pos) >= g_stalled_noise_threshold)) );
}

//---------------------------------------------------------------

struct DynamicSync {
	double dif_avg = 0.0;       // sliding average of error (~15-20 strokes window)
	double script_offset = 0.0; // global script time offset (ms)
	double base_corr = 50.0;    // equivalent of the base 50.0 constant
	bool initialized = false;

	void reset() {
		dif_avg = 0.0;
		script_offset = 0.0;
		base_corr = 50.0;
		initialized = false;
	}

	// Called after each stroke completes
	double update_and_get_corr(double dif) {
		// 1. Discard one-off anomalies (pause, packet drop, etc.)
		dif = std::clamp(dif, -200.0, 200.0);

		if (!initialized) {
			dif_avg = dif;
			initialized = true;
		}
		else {
			// alpha = 0.07 corresponds to smoothing over ~15-20 strokes
			constexpr double alpha = 0.07;
			dif_avg = alpha * dif + (1.0 - alpha) * dif_avg;
		}

		// 2. Slowly pull the global script offset to bring dif_avg -> 0.
		// Dead zone ±5 ms removes unnecessary "floating" near zero.
		if (std::abs(dif_avg) > 5.0) {
			constexpr double k_offset = 0.15; // smooth error transfer to offset
			const double step = k_offset * dif_avg;

			script_offset -= step; // shift script playback time
			dif_avg -= step; // immediately account for the shift in the accumulated average to avoid over-correction

			// 3. Adjust the base compression constant using the exact formula
			// (accounting for the fact that script_offset absorbed part of the offset)
			base_corr = std::clamp(base_corr + 0.45 * step, 10.0, 90.0);
		}

		// 4. Fast loop for the current stroke (the working formula)
		return base_corr + 0.45 * dif;
	}
};

inline int get_shifted_video_pos(int video_pos)
{
	//return video_pos;
	return video_pos - 50 - g_funscript_time_shift_ms;
}

struct FredorchPhaseCorrector {
	double residual_bias_ms = 0.0;
	double prev_dif = 0.0;
	bool has_prev = false;
	int call_n = 0;
	std::map<int, double> corrections;

	double base_bias(double dur_ms) {
		/*call_n++;

		if (call_n == 2)
		{
			return 50;
		}*/

		return 0;

		/*if (dur_ms <= 1.0) return 65.0;
		const double speed_units_s = std::abs(delta_pos) / (dur_ms / 1000.0);
		const double t = std::clamp((speed_units_s - 60.0) / 260.0, 0.0, 1.0);
		return 10.0 * (1.0 - t) + 70.0 * t;*/
	}

	void reset() {
		residual_bias_ms = 0.0;
		prev_dif = 0.0;
		has_prev = false;
		call_n = 0;
		corrections.clear();
	}

	double get_corr(int completed_stroke_id, double dif, double next_dur_ms) {
		//return 0.45 * dif;
		return 50.0 + 0.45 * dif;

		/*auto it = corrections.find(completed_stroke_id);
		if (it != corrections.end()) {
			corrections.erase(corrections.begin(), std::next(it));
		}

		const double base = base_bias(next_delta_pos, next_dur_ms);

		if (std::abs(dif) > 250.0) {
			has_prev = false;
			const double corr = std::clamp(base + residual_bias_ms, -120.0, 120.0);
			corrections[completed_stroke_id + 2] = corr;
			return corr;
		}

		if (has_prev) {
			const double extra_drift = dif - prev_dif;
			if (std::abs(extra_drift) < 250.0) {
				residual_bias_ms = std::clamp(0.75 * residual_bias_ms + 0.25 * extra_drift, -60.0, 60.0);
			}
		}
		prev_dif = dif;
		has_prev = true;

		const double eff_dif = (std::abs(dif) < 12.0) ? 0.0 : dif;
		const double corr = std::clamp(base + residual_bias_ms + 0.45 * eff_dif, -120.0, 120.0);

		corrections[completed_stroke_id + 2] = corr;
		return corr;*/
	}
};

//---------------------------------------------------------------

class LockFreeSplineStorage {
public:
	LockFreeSplineStorage(size_t total_strokes, int start_id = 0)
		: splines_(total_strokes), start_id_(start_id) {}

	void setSpline(int stroke_id, std::vector<fredorch_splined_data> data) {
		int idx = stroke_id - start_id_;
		splines_[idx] = std::move(data);
		last_ready_idx_.store(idx, std::memory_order_release);
		last_ready_idx_.notify_all();
	}

	std::vector<fredorch_splined_data>* waitAndGetSpline(int stroke_id) {
		int idx = stroke_id - start_id_;
		if (idx < 0 || idx >= static_cast<int>(splines_.size())) {
			return nullptr;
		}

		int current = last_ready_idx_.load(std::memory_order_acquire);

		// Wait until the required index is computed OR abort is triggered
		while (current < idx && !is_aborted_.load(std::memory_order_acquire)) {
			last_ready_idx_.wait(current, std::memory_order_acquire);
			current = last_ready_idx_.load(std::memory_order_acquire);
		}

		// If the required index is already computed, return it, even if abort was pressed later!
		if (current >= idx) {
			return &splines_[idx];
		}

		return nullptr; // Thread was interrupted before reaching this stroke_id
	}

	void abort() {
		is_aborted_.store(true, std::memory_order_release);
		last_ready_idx_.notify_all(); // Wake up all waiters
	}

public:
	std::vector<std::vector<fredorch_splined_data>> splines_;
	int start_id_;
	std::atomic<int> last_ready_idx_{-1};
	std::atomic<bool> is_aborted_{false};
};

//---------------------------------------------------------------

QString formatString(QString str) {
	QStringView view(str);
	auto notNewline = [](QChar c) { return c != u'\n'; };

	auto first = std::ranges::find_if(view, notNewline);
	if (first == view.end()) {
		return QStringLiteral("\n\t");
	}

	auto last = std::ranges::find_if(view | std::views::reverse, notNewline).base();

	str = QStringView(first, last).toString();

	str.replace(u'\n', QStringLiteral("\n\t"));
	str.prepend(u"\n\t");

	return str;
}

//---------------------------------------------------------------
// Notes:
// * 10 register slots are available for specifying two movements per 1 slot (pos1, speed1, pos2, speed2).
// * For movement implementation we use a ring buffer: first 5 slots define the first stroke, the next 5 define the second stroke.
// While the device executes one half of the slots, we rewrite the other half.
// * Unused slots can be zeroed out - the device skips them instantly.
// * A plateau - hold zone - pause - a point of full device stop - is emulated by Loop Off - the device automatically reaches slot 10 and stops,
// after Loop On it starts playing from the very first slot, skipping zeroed ones.
//
// Main algorithm idea:
// Depending on where we currently are in terms of the device movement state:
//	* In motion:
//		* prepare data for the next movement and check if there is a plateau at the end of the current movement
//        (note: the next stroke may also start with a plateau after spline generation)
//		* current movement ends without a plateau (start_to_run_video_time == -1)
//			* write the next movement data to the other half of the slots
//		* current movement ends with a plateau (start_to_run_video_time > 0)
//			* Perform Loop Off
//			* on the left side: clear the right slots if the next movement has a plateau (only non-empty ones)
//			* on the right side: clear the left slots if the next movement has a plateau (only non-empty ones)
//			* wait for the movement to finish
//	* On a plateau:
//		* write the next movement to the same half of the slots where we currently are (left or right)
//		* wait for the plateau to end
//		* Perform Loop On
//
// Constraints:
//	when generating pauses, it is important that pauses and movements between them have a minimum duration of 200+ ms (preferably 300ms)
//	it is difficult to detect the end of movement as it introduces a delay of ~100ms (50-80ms camera + ~30ms to recognize it as a stop)
//---------------------------------------------------------------
void run_fredorch_funscript()
{
	std::function<void()> cleanup = [] {};
	g_results_file_path = g_root_dir + "\\res_data\\!results_" + get_cur_time_str() + ".txt";
	g_results_file_data.clear();
	QString funscript_fname, last_load_funscript_fname, last_load_funscript_video_filepath;
	double d_cur_from_search_start_pos, d_exp_from_search_start_pos, cur_pos, search_start_pos;
	__int64 msec_video_cur_pos, msec_video_prev_pos;
	int frame_video_pos;
	double dt = 0, dmove = 0;
	double dpos;
	double cur_speed, prev_cur_speed = 0, action_start_speed;
	int start_video_pos, cur_video_pos = 0;
	bool fredorch_connected = false;

	g_funscript_time_shift_ms = g_funscript_time_shift_ms_default;
	g_zero_pos_mm = 0.0;

	double prev_rate = 1;
	int prev_max_device_pos = g_max_device_pos;
	QString last_play_video_filepath;
	fredorch_funscript_data ffd;
	bool get_res = true;
	double cur_set_hismith_speed = 0;
	int res;

	std::thread* p_save_results = NULL;

	LARGE_INTEGER start_time, cur_time, prev_get_pos_time, Frequency;
	LARGE_INTEGER prev_vp_st_poll_time;
	QueryPerformanceFrequency(&Frequency);


	//-----------------------------------------------------

	if (!get_fredorch_statistics_data(g_fd))
	{
		return cleanup();
	}

	//-----------------------------------------------------
	// Only the WinRT BLE transport supports the Fredorch F21S.
	if (!g_pW || !g_pW->ui || g_pW->ui->DeviceConnectionTypes->currentText() != g_winrt_ble)
	{
		error_msg("Only the WinRT BLE transport is supported for the Fredorch F21S");
		return cleanup();
	}

	int cur_idx = g_pW->ui->Devices->currentIndex();
	if (cur_idx < 0 || cur_idx >= g_pW->ui->Devices->count())
	{
		error_msg("No BLE device selected in the device list.\nPlease press \"Refresh Devices\" first.");
		return cleanup();
	}

	uint64_t ble_address = g_pW->ui->Devices->itemData(cur_idx).toULongLong();
	if (ble_address == 0)
	{
		error_msg("Invalid BLE address stored in the device list.\nPlease press \"Refresh Devices\" first.");
		return cleanup();
	}
	// Capture the display label of the selected device (e.g.
	// "Fredorch F21S (YXlinksSPP)"). It is used for NAME-based matching when the
	// stored MAC is not seen again in a re-scan after a link loss.
	const QString ble_device_name = g_pW->ui->Devices->itemText(cur_idx);

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame;
	cv::VideoCapture capture;
	CurDirection cur_dir;

	if (!init_camera(capture))
	{
		return cleanup();
	}

	g_threaded_capture.start(&capture);

	cleanup = [&capture, prev = std::move(cleanup)] {
		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();
		prev();
	};

	cleanup = [&fredorch_connected, prev = std::move(cleanup)] {
		if (fredorch_connected)
		{
			qDebug().noquote() << QString("run_fredorch_funscript: disconnect_from_fredorch");
			g_pW->disconnect_from_fredorch();
			fredorch_connected = false;
		}
		prev();
	};

	g_results_file_data += QString(
		"webcam_name:%1\n"
		"webcam_frame_width:%2\n"
		"webcam_frame_height:%3\n"
		"webcam_fps:%4\n"
		"webcam_focus:%5\n"
		"webcam_end_to_end_latency:%6\n")
		.arg(g_pW->ui->Webcams->itemText(g_pW->ui->Webcams->currentIndex()))
		.arg(g_webcam_frame_width)
		.arg(g_webcam_frame_height)
		.arg(g_webcam_fps)
		.arg(g_webcam_focus)
		.arg(g_webcam_end_to_end_latency);

	//-----------------------------------------------------
	// Connecting to video player with already opened video

	g_threaded_player_status.connect_to_player();
	g_video_player_status = g_threaded_player_status.make_video_player_status();
	get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
	g_actual_video_pos = cur_video_pos;
	prev_rate = g_video_player_status.rate;

	g_results_file_data += QString(
		"video_player_type:%1\n"
		"is_video_player_time_in_milliseconds:%2\n"
		"video_player_sys_time:%3\n")
		.arg(VideoPlayerTypesUtils::to_string(g_video_player_type))
		.arg(g_is_video_player_time_in_milliseconds)
		.arg(g_video_player_status.sys_time);

	//-----------------------------------------------------

	if (!get_fredorch_statistics_data(g_fd))
	{
		return cleanup();
	}

	g_results_file_data += QString("g_fredorch_start_delay:%1 g_fredorch_get_video_play_run_status_delay:%2\n")
		.arg(g_fredorch_start_delay)
		.arg(g_fredorch_get_video_play_run_status_delay);
	g_results_file_data += QString("\n");

	g_results_file_data += QString("get_fredorch_statistics_data:\n");
	g_results_file_data += QString("-----------------------------\n");
	g_results_file_data += QString("fredorch.positions_data:\n");
	for (int i = 0; i < g_fd.positions_data.size(); i++)
	{
		g_results_file_data += QString("device_pos:%1 device_real_move_in_mm:%2\n")
			.arg(g_fd.positions_data[i].first)
			.arg(g_fd.positions_data[i].second);
	}
	g_results_file_data += QString("fredorch.speeds_data:\n");
	for (int i = 0; i < g_fd.speeds_data.size(); i++)
	{
		g_results_file_data += QString("device_speed:%1 device_real_speed_in_mm_per_second:%2\n")
			.arg(g_fd.speeds_data[i].first)
			.arg(g_fd.speeds_data[i].second);
	}
	g_results_file_data += QString("-----------------------------\n");
	g_results_file_data += QString("\n");

		_set_se_translator(trans_func);
	PVOID vehHandle = AddVectoredExceptionHandler(1, ExceptionTraceManager::VehHandler);

	if (g_initial_start)
	{
		g_initial_start = false;
		g_pause = true;
		show_msg(QString("Pausing execution funscript at the begining\n%1").arg(get_add_msg_data()),
			5000, MessageType::Always, g_modify_funscript);
	}

	auto _fredorch_LoopOff = [] {
		if (!g_pW->fredorch_LoopOff())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: fredorch_LoopOff() failed", 5000, MessageType::Always);
			g_pause = true;
			return false;
		}
		return true;
	};

	auto _fredorch_LoopOn = [] {
		if (!g_pW->fredorch_LoopOn())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: fredorch_LoopOn() failed", 5000, MessageType::Always);
			g_pause = true;
			return false;
		}
		return true;
	};

	auto _fredorch_Play = [] {
		if (!g_pW->fredorch_Play())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: fredorch_Play() failed", 5000, MessageType::Always);
			g_pause = true;
			return false;
		}
		return true;
	};

	auto _fredorch_Pause = [] {
		if (!g_pW->fredorch_Pause())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: fredorch_Pause() failed", 5000, MessageType::Always);
			g_pause = true;
			return false;
		}
		return true;
	};

	try
	{
		while (!g_stop_run)
		{
			g_runing_funscript_fredorch = false;

			if (g_pause)
			{
				if (fredorch_connected)
				{
					qDebug().noquote() << QString("run_fredorch_funscript: disconnect_from_fredorch");
					g_pW->disconnect_from_fredorch();
					fredorch_connected = false;
				}

				g_video_cur_actions_end_time = -1;

				do
				{
					event_pump_pause(100);
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
					g_actual_video_pos = cur_video_pos;
					if (prev_rate != g_video_player_status.rate)
					{
						prev_rate = g_video_player_status.rate;
						g_update = true;
					}

					if (g_update && g_pause)
					{
						show_cur_execution_status(QString("Paused execution funscript.\n"), 2000);
					}
				} while (!g_stop_run && g_pause);

				if (g_stop_run)
					break;
			}

			//// BLE link-loss
			//if (g_pW->m_fredorch && g_pW->m_fredorch->isLinkLost())
			//{
			//	g_pW->m_fredorch->clearLinkLost();
			//	show_msg("ERROR: Lost connection with the device (loop + play mode).\nTrying to find and re-connect the device ...", 5000, MessageType::Always);
			//	const bool reconnected =
			//		g_pW->fredorch_reconnect_after_link_loss(ble_address, ble_device_name);
			//	if (!reconnected)
			//	{
			//		show_msg("ERROR: Failed to re-connect the device after link loss.", 5000, MessageType::Always);
			//		g_update = true;
			//		g_pause = true;
			//		continue;
			//	}
			//}

			if (g_video_freezed)
			{
				do
				{
					event_pump_pause(100);
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
					g_actual_video_pos = cur_video_pos;
				} while (g_video_freezed && !g_stop_run && !g_pause);
			}
			else
			{
				g_video_player_status = g_threaded_player_status.make_video_player_status();
				get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
				g_actual_video_pos = cur_video_pos;

				if (g_video_freezed)
				{
					do
					{
						event_pump_pause(100);
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
						g_actual_video_pos = cur_video_pos;
					} while (g_video_freezed && !g_stop_run && !g_pause);
				}
			}
			last_play_video_filepath = g_video_player_status.video_filepath;

			if (g_stop_run || g_pause)
			{
				continue;
			}

			if (last_load_funscript_video_filepath != last_play_video_filepath)
			{
				g_funscript_time_shift_ms = g_funscript_time_shift_ms_default;
				QFileInfo info(last_play_video_filepath);
				funscript_fname = QDir::toNativeSeparators(info.path() + "/" + info.completeBaseName() + ".funscript");

				if (!((funscript_fname.size() > 0) && QFile::exists(funscript_fname)))
				{
					if ((funscript_fname.size() > 0) && !QFile::exists(funscript_fname))
					{
						show_msg(QString("WARNING: Funscript not found (for current video): %1").arg(funscript_fname), 5000);
					}

					do
					{
						event_pump_pause(100);
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
					} while (last_play_video_filepath == g_video_player_status.video_filepath && !g_stop_run && !g_pause && !g_update);

					if (g_update)
					{
						g_update = false;
						g_update_cvar.notify_all();
					}

					continue;
				}
			}

			//-----------------------------------------------------
			// Load Funscript data

			if ((last_load_funscript_fname != funscript_fname) || g_was_change_in_use_modify_funscript_functions)
			{
				last_load_funscript_fname = funscript_fname;
				last_load_funscript_video_filepath = last_play_video_filepath;

				g_change_in_use_modify_funscript_functions_mutex.lock();
				bool get_data = get_fredorch_funscript_data(funscript_fname, ffd);
				g_was_change_in_use_modify_funscript_functions = false;
				g_change_in_use_modify_funscript_functions_mutex.unlock();

				if (!get_data)
				{
					do
					{
						event_pump_pause(100);
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
					} while (last_play_video_filepath == g_video_player_status.video_filepath && !g_stop_run && !g_pause && !g_update);

					if (g_update)
					{
						g_update = false;
						g_update_cvar.notify_all();
					}

					continue;
				}
			}

			bool found_start = false;
			double pos_offset;
			int search_video_pos;
			int cur_plan_stroke_id = -1;
			int cur_run_stroke_id = -1;
			int cur_spline_id = -1;
			int first_cur_stroke_id = -1;
			int hold_zone_spline_id = -1;
			int stroke_begin_id = -1;
			int stroke_end_id = -1;
			QString start_info;

			g_video_player_status = g_threaded_player_status.make_video_player_status();

			if (!g_video_player_status.is_paused)
			{
				g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
				g_video_player_status = g_threaded_player_status.make_video_player_status();
			}

			get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
			g_actual_video_pos = cur_video_pos;
			search_video_pos = get_shifted_video_pos(cur_video_pos);
			prev_rate = g_video_player_status.rate;

			for (cur_plan_stroke_id = 0; cur_plan_stroke_id < ffd.strokes_info.size(); cur_plan_stroke_id++)
			{
				if ( (ffd.strokes_info[cur_plan_stroke_id].stroke_dir == forward) &&
					((int)((double)(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first - search_video_pos) / g_video_player_status.rate) > g_fredorch_start_delay + g_fredorch_get_video_play_run_status_delay))
				{
					found_start = true;
					first_cur_stroke_id = cur_plan_stroke_id;
					break;
				}
			}

			if (!found_start)
			{
				show_msg(QString("NOTE: There is not funscript data at this video pos in forward dirrection\nThe first action is at: %1").arg(VideoTimeToStr(ffd.funscript_data[0].first).c_str()), 5000, MessageType::Always);
				do
				{
					event_pump_pause(100);
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
					g_actual_video_pos = cur_video_pos;
					if (ffd.funscript_data.size() > 0)
					{
						if (get_shifted_video_pos(cur_video_pos) < ffd.funscript_data[ffd.funscript_data.size() - 1].first)
						{
							break;
						}
					}

				} while ((last_play_video_filepath == g_video_player_status.video_filepath) && !g_stop_run && !g_pause && !g_update);

				if (g_update)
				{
					g_update = false;
					g_update_cvar.notify_all();
				}

				continue;
			}

			cur_plan_stroke_id = first_cur_stroke_id;
			stroke_begin_id = ffd.strokes_info[first_cur_stroke_id].stroke_begin_id;
			stroke_end_id = ffd.strokes_info[first_cur_stroke_id].stroke_end_id;

			start_info += QString("\n\tfirst_cur_stroke_id:%1 stroke_begin_time:%2 search_video_pos:%3 cur_video_pos:%4")
				.arg(first_cur_stroke_id)
				.arg(VideoTimeToStr(ffd.funscript_data[stroke_begin_id].first).c_str())
				.arg(VideoTimeToStr(search_video_pos).c_str())
				.arg(VideoTimeToStr(cur_video_pos).c_str());

			if ((int)((double)(ffd.funscript_data[stroke_begin_id].first - search_video_pos) / g_video_player_status.rate) > 10000)
			{
				show_msg(QString("NOTE: The first funscript video action will be afte %1 seconds at pos: %2")
					.arg((int)((double)(ffd.funscript_data[stroke_begin_id].first - search_video_pos) / (g_video_player_status.rate * 1000.0)))
					.arg(VideoTimeToStr(ffd.funscript_data[stroke_begin_id].first).c_str()), 5000, MessageType::Always);
			}

			{
				int last_i = 0;
				for (int i = stroke_begin_id + 1; i < ffd.funscript_data.size(); i++)
				{
					if ((ffd.funscript_data[i].first - ffd.funscript_data[i - 1].first) < 10000)
					{
						last_i = i;
					}
					else
					{
						break;
					}
				}
				g_video_cur_actions_end_time = ffd.funscript_data[last_i].first;
				g_video_cur_actions_start_pos = ffd.funscript_data[stroke_begin_id].second;
			}

			if (g_stop_run || g_pause)
			{
				continue;
			}

			struct results_data
			{
				QString add_info;
			};
			std::vector<results_data> results(ffd.strokes_info.size() - first_cur_stroke_id);
			int results_size = 0;

			uint64_t pool_size_bytes = min(static_cast<uint64_t>(g_webcam_fps *
				((double)(ffd.funscript_data[ffd.funscript_data.size() - 1].first + 200 - get_shifted_video_pos(cur_video_pos)) / (g_video_player_status.rate * 1000.0)) *
				(double)sizeof(FrameData) * 1.2), 1ULL << 30); // no more than 1 Gbyte
			std::pmr::monotonic_buffer_resource mem_pool(pool_size_bytes);
			std::pmr::deque<FrameData> frames_data_history(&mem_pool);

			int dtime = 0;

			if (!fredorch_connected)
			{
				g_zero_pos_mm = 0.0;

				//-----------------------------------------------------
				// Connecting to Fredorch F21S
				// (the controller sends the Program Mode init sequence on connect)

				show_msg("", 0, MessageType::Clean);
				show_msg(QString("Connecting to Fredorch F21S ..."), 5000, MessageType::Always);

				qDebug().noquote() << QString("run_fredorch_funscript: connect_to_fredorch");
				if (!g_pW->connect_to_fredorch(QString::number(ble_address, 16)))
				{
					show_msg("", 0, MessageType::Clean);
					show_msg("ERROR: Connect To Fredorch: failed", 5000, MessageType::Always);
					g_pause = true;
					continue;
				}
				fredorch_connected = true;

				// BLE notification pipeline stability probe: after a warm-reconnect the
				// YXlinksSPP bridge's FFB2 notification pipeline enters a repeating
				// silence/burst cycle lasting ~18 s. Wait for STABLE activity before
				// sending any move/play commands.
				if (!g_pW->fredorch_waitForBleNotifications())
				{
					show_msg("", 0, MessageType::Clean);
					show_msg("ERROR: BLE notification pipeline probe timed out.\nThe device may not respond to commands.", 5000, MessageType::Always);
					g_pause = true;
					continue;
				}

				//-----------------------------------------------------
				// Getting Fredorch F21S zero location

				show_msg("", 0, MessageType::Clean);
				show_msg("Getting Fredorch F21S zero location ...", 5000, MessageType::Always);

				qDebug().noquote() << QString("run_fredorch_funscript: fredorch_moveTo");
				if (!g_pW->fredorch_moveTo(0, {
					{10, 5, 0, 5},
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
					show_msg("", 0, MessageType::Clean);
					show_msg("ERROR: Getting Fredorch F21S zero location: fredorch_moveTo(...) failed", 5000, MessageType::Always);
					g_pause = true;
					continue;
				}

				if (!_fredorch_LoopOff())
				{
					continue;
				}
				if (!_fredorch_Play())
				{
					continue;
				}

				FredorchFramesData::clear();
				if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true, true))
				{
					show_msg("", 0, MessageType::Clean);
					show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
					g_pause = true;
					continue;
				}
				is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, false);

				do
				{
					if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
					{
						show_msg("", 0, MessageType::Clean);
						show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
						g_pause = true;
						break;
					}
				} while (!is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, true) && !g_stop_run);

				if (!_fredorch_Pause())
				{
					continue;
				}

				FredorchFramesData::clear();
				if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true, true))
				{
					show_msg("", 0, MessageType::Clean);
					show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
					g_pause = true;
					continue;
				}

				if (g_stop_run || g_pause)
				{
					continue;
				}
			}

			LockFreeSplineStorage splines_storage(ffd.strokes_info.size() - first_cur_stroke_id, first_cur_stroke_id);

			prev_max_device_pos = g_max_device_pos;

			start_info += QString("\n\tg_max_device_pos:%1").arg(g_max_device_pos);

			auto start_splines_worker = [&splines_storage, &ffd, &prev_max_device_pos](int start_stroke_id) {
				return std::jthread([&splines_storage, &ffd, start_stroke_id, &prev_max_device_pos](std::stop_token stoken) {
					std::vector<fredorch_splined_data> result;
					for (int id = start_stroke_id; id < static_cast<int>(ffd.strokes_info.size()); ++id) {
						if (stoken.stop_requested()) {
							splines_storage.abort();
							return;
						}

						QString error_details;

						if (prev_max_device_pos != g_max_device_pos)
						{
							splines_storage.abort();
							return;
						}

						if (!generate_fredorch_splined_funscript(ffd, ffd.strokes_info[id].stroke_begin_id,
							ffd.funscript_data[ffd.strokes_info[id].stroke_begin_id].first,
							result.size() > 0 ? result.back().device_pos : -1,
							ffd.strokes_info[id].stroke_end_id,
							g_fd, prev_max_device_pos, 1, g_max_segments, g_max_segments_between_plateaus,
							g_min_move_duration_near_plateau_planned_ms, g_min_plateau_planned_ms, g_min_stroke_duration_planned_ms,
							g_max_hold_zone_epsilon, g_min_segment_duration_forward_ms, g_min_segment_duration_backward_ms, result, &error_details))
						{
							show_msg("", 0, MessageType::Clean);
							show_msg(QString("ERROR: generate_fredorch_splined_funscript(...) failed\n----------\n") + error_details + "----------\n", 5000, MessageType::Always);
							splines_storage.abort();
							return;
						}

						splines_storage.setSpline(id, std::move(result));
					}
					});
			};

			std::jthread get_splines = start_splines_worker(first_cur_stroke_id);

			start_video_pos = cur_video_pos;
			QString start_video_name = g_video_player_status.video_filepath;

			bool position_was_aligned = false;
			bool video_was_paused = g_video_player_status.is_paused;
			int dev_req_start_pos = FredorchSplinePlanner::devPosForSecond(g_fd.positions_data, ffd.funscript_data[stroke_begin_id].second, prev_max_device_pos);
			double dev_req_start_pos_mm = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, dev_req_start_pos);
			int start_strokes_device_pos = dev_req_start_pos;

			FredorchFramesData::clear();
			if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
			{
				get_splines.request_stop();
				show_msg("", 0, MessageType::Clean);
				show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
				g_pause = true;
				continue;
			}

			if (std::abs(cur_pos + g_zero_pos_mm - dev_req_start_pos_mm) <= 5)
			{
				position_was_aligned = true;
			}
			else
			{
				if (!g_pW->fredorch_waitForPendingEchoes())
				{
					get_splines.request_stop();
					show_msg("", 0, MessageType::Clean);
					show_msg(QString("ERROR: fredorch_waitForPendingEchoes() failed (BLE echo lost — control lost)"), 5000, MessageType::Always);
					g_pause = true;
					continue;
				}

				if (!g_pW->fredorch_moveTo(0, {
					{dev_req_start_pos, 5, dev_req_start_pos, 5},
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
					get_splines.request_stop();
					show_msg("", 0, MessageType::Clean);
					show_msg(QString("ERROR: Setting device start pos:%1 : fredorch_moveTo(...) failed").arg(dev_req_start_pos), 5000, MessageType::Always);
					g_pause = true;
					continue;
				}

				if (!_fredorch_Play())
				{
					continue;
				}

				FredorchFramesData::clear();
				if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
				{
					get_splines.request_stop();
					if (!_fredorch_Pause())
					{
						continue;
					}
					show_msg("", 0, MessageType::Clean);
					show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
					g_pause = true;
					continue;
				}
				is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, false);

				do
				{
					if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
					{
						get_splines.request_stop();
						show_msg("", 0, MessageType::Clean);
						show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
						g_pause = true;
						break;
					}
				} while (!is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, true) && !g_stop_run);
				if (!_fredorch_Pause())
				{
					continue;
				}

				double pos_diff = (cur_pos - g_zero_pos_mm) - dev_req_start_pos_mm;
				g_zero_pos_mm += pos_diff;

				position_was_aligned = true;
			}

			g_video_player_status = g_threaded_player_status.make_video_player_status();
			get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
			g_actual_video_pos = cur_video_pos;
			start_time = cur_time;
			start_video_pos = cur_video_pos;

			if (!g_video_player_status.is_paused)
			{
				g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
				get_splines.request_stop();
				continue;
			}

			if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions ||
				(last_play_video_filepath != g_video_player_status.video_filepath) ||
				(get_shifted_video_pos(cur_video_pos) != search_video_pos) ||
				(prev_rate != g_video_player_status.rate))
			{
				get_splines.request_stop();
				continue;
			}

			if (g_update)
			{
				std::lock_guard lk(g_update_mutex);
				g_update = false;
				g_update_cvar.notify_all();
			}

			std::vector<fredorch_splined_data> all_splined_data;
			all_splined_data.reserve(ffd.strokes_info.size() * g_max_segments);

			FredorchPhaseCorrector phase_corrector;
			phase_corrector.reset();

			std::vector<fredorch_splined_data> splined_data, sub_splined_data;
			std::vector<fredorch_move_steps_info> fmsi;
			std::map<int, int> stroke_expected_start_ms; // stroke_id -> expected_time_to_action_start
			std::map<int, int> stroke_expected_end_ms; // stroke_id -> expected_time_to_action_end
			std::map<int, int> stroke_updated_expected_end_ms;
			std::map<int, double> stroke_expected_start_pos_mm;
			std::map<int, double> stroke_expected_end_pos_mm;
			std::map<int, TurnaroundPeak> stroke_peak_end;
			std::map<int, int> stroke_peak_diff_vs_expected;
			std::map<int, std::vector<fredorch_splined_data>> stroke_splined_data; // stroke_id -> std::vector<fredorch_splined_data>

			int fsi_begin, fsi_end;
			QString actions_end_with = "success", add_info;
			int prev_cur_video_pos;
			cur_spline_id = 0;
			g_fredorch_slots_info.clear();

			g_video_player_status = g_threaded_player_status.make_video_player_status();
			get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
			g_actual_video_pos = cur_video_pos;
			prev_cur_video_pos = cur_video_pos;
			prev_vp_st_poll_time = g_video_player_status.poll_time;

			bool is_after_hold = false;
			int cur_run_sub_splined_expected_time_to_action_start = -1;
			int cur_run_sub_splined_expected_time_to_action_end = -1;
			int start_to_run_video_time = -1;
			int start_to_run_pos = -1;
			double corr = 0;

			cur_dir = unknown;
			FredorchFramesData::clear();
			cur_plan_stroke_id = first_cur_stroke_id;
			cur_run_stroke_id = first_cur_stroke_id;

			auto pause_run = [&cur_video_pos, &cur_time, &add_info](QString msg) {
				add_info += formatString(msg);
				show_msg("", 0, MessageType::Clean);
				show_msg(msg, 5000, MessageType::Always);

				g_threaded_player_status.stop();
				g_video_player_status = g_threaded_player_status.make_video_player_status();
				get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
				g_actual_video_pos = cur_video_pos;

				if (!g_video_player_status.is_paused)
				{
					g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
					g_video_player_status = g_threaded_player_status.make_video_player_status();
				}

				if (msg.startsWith("error", Qt::CaseInsensitive))
				{
					g_pause = true;
					add_info += "\n\tset g_pause == true";
				}
			};

			auto get_cur_video_pos_str = [&start_video_pos, &cur_time, &start_time, &Frequency] {
				QueryPerformanceCounter(&cur_time);
				int _cur_video_pos = start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate);
				return QString("%1 => %2")
				.arg(_cur_video_pos)
				.arg(VideoTimeToStr(_cur_video_pos).c_str());
			};

			auto make_stop_checks = [&last_play_video_filepath, &cur_video_pos, &search_video_pos, &prev_rate,
				&video_was_paused, &results, &cur_run_stroke_id, &first_cur_stroke_id, &add_info, &prev_cur_video_pos, &pause_run] {
				bool res = false;

				if ((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) > 300)
				{
					pause_run(QString("NOTE: Video time was jumped forward")
						.arg(cur_video_pos)
						.arg(prev_cur_video_pos));
				}
				else if ((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) < -300)
				{
					pause_run(QString("NOTE: Video time was jumped backward")
						.arg(cur_video_pos)
						.arg(prev_cur_video_pos));
				}
				else if (g_video_player_status.rate != 1.0)
				{
					pause_run(QString("ERROR: Video speed rate: %1 != 1.0 (only 1.0 is supported now)")
						.arg(g_video_player_status.rate));
				}
				/*else if (prev_rate != g_video_player_status.rate)
				{
					pause_run(QString("NOTE: Video speed rate was changed to: %1 (only 1.0 is supported now)")
						.arg(g_video_player_status.rate));
				}*/
				else if (g_video_player_status.is_paused)
				{
					pause_run(QString("NOTE: Video Player was paused"));
				}
				else if (last_play_video_filepath != g_video_player_status.video_filepath)
				{
					pause_run(QString("NOTE: Played video was changed"));
				}
				else if (g_stop_run)
				{
					pause_run(QString("NOTE: Stopping execution"));
				}
				else if (g_pause)
				{
					pause_run(QString("NOTE: Pausing execution"));
				}
				else if (g_video_freezed)
				{
					pause_run(QString("ERROR: Video Player was freezed"));
				}
				else if (g_was_change_in_use_modify_funscript_functions)
				{
					pause_run(QString("NOTE: Was changed usage of modify funscript functions (not supported now)"));
				}
				else if (g_pW && g_pW->isFredorchBatchRetryFailed())
				{
					pause_run(QString("ERROR: isFredorchBatchRetryFailed() == true (BLE echo lost — control lost)"));
				}
				else
				{
					res = true;
				}

				if (!res)
				{
					results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
				}
				return res;
			};

			auto get_all_latest_states = [&capture, &frame, &cur_pos, &frame_video_pos, &msec_video_cur_pos, &cur_dir, &frames_data_history,
				&prev_vp_st_poll_time, &prev_cur_video_pos, &cur_video_pos, &add_info, &last_play_video_filepath, &prev_rate,
				&start_video_pos, &start_time, &cur_time, &prev_get_pos_time, &Frequency, &make_stop_checks, &pause_run] {
				if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
				{
					pause_run("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed");
					return false;
				}
				QueryPerformanceCounter(&cur_time);
				/*if ((int)(time_diff_in_milliseconds(cur_time, prev_get_pos_time, Frequency)) > g_cpu_freezes_timeout)
				{
					return false;
				}
				prev_get_pos_time = cur_time;
				*/

				{
					__int64 start_time_in_ms = (start_time.QuadPart * (__int64)1000) / Frequency.QuadPart;
					__int64 frame_time_in_ms = g_delta_frame_read_time_vs_video_time + msec_video_cur_pos - g_webcam_end_to_end_latency;
					frame_video_pos = start_video_pos + (int)((double)(frame_time_in_ms - start_time_in_ms) * g_video_player_status.rate);
					frames_data_history.push_back({ cur_pos, frame_video_pos });
				}

				prev_vp_st_poll_time = g_video_player_status.poll_time;
				g_video_player_status = g_threaded_player_status.getLatestState();
				prev_cur_video_pos = cur_video_pos;
				get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
				g_actual_video_pos = cur_video_pos;

				if (g_video_player_status.poll_time.QuadPart != prev_vp_st_poll_time.QuadPart)
				{
					update_start_video_pos(start_video_pos, cur_video_pos, cur_time, start_time, Frequency, add_info);
				}

				if (!make_stop_checks())
				{
					return false;
				}

				if (g_update && !g_pause)
				{
					show_cur_execution_status(QString("Runing!\n"), 2000);
				}

				return true;
			};

			auto get_splined_data = [&splines_storage, &add_info, &get_cur_video_pos_str, &ffd, &pause_run, &prev_max_device_pos,
			&get_splines, &start_splines_worker, &first_cur_stroke_id, &stroke_splined_data](int stroke_id, int set_time, std::vector<fredorch_splined_data> &splined_data) {
				std::vector<fredorch_splined_data> sub_splined_data_tmp;
				std::vector<fredorch_splined_data>* p_splined_data_tmp;
				bool max_device_pos_changed = false;
				int cur_max_device_pos = g_max_device_pos;
				int set_device_pos = -1;
				bool need_regenerate = false;

				splined_data.clear();

				if (prev_max_device_pos != cur_max_device_pos)
				{
					add_info += QString("\n\tg_max_device_pos:%1").arg(cur_max_device_pos);
					prev_max_device_pos = cur_max_device_pos;
					max_device_pos_changed = true;
					need_regenerate = true;
				}

				if (stroke_id != first_cur_stroke_id)
				{
					if (!stroke_splined_data.contains(stroke_id - 1))
					{
						pause_run(QString("ERROR: get_splined_data: %1 : !stroke_splined_data.contains(stroke_id:%2 - 1), first_cur_stroke_id:%3")
							.arg(get_cur_video_pos_str())
							.arg(stroke_id)
							.arg(first_cur_stroke_id));
						return false;
					}
					set_device_pos = stroke_splined_data[stroke_id - 1].back().device_pos;
				}

				if (!need_regenerate)
				{
					add_info += QString("\n\tget_splined_data: started... : %1 : stroke_id:%2")
						.arg(get_cur_video_pos_str())
						.arg(stroke_id);

					p_splined_data_tmp = splines_storage.waitAndGetSpline(stroke_id);
					if (p_splined_data_tmp == nullptr)
					{
						pause_run(QString("ERROR: get_splined_data: %1 : splines_storage.waitAndGetSpline(stroke_id:%2) == nullptr")
							.arg(get_cur_video_pos_str())
							.arg(stroke_id));
						return false;
					}

					int _hold_zone_spline_id = get_hold_zone_spline_id(*p_splined_data_tmp, 0);

					if (_hold_zone_spline_id == -1)
					{
						need_regenerate = true;
					}
				}

				if (!need_regenerate)
				{
					if (set_device_pos != -1)
					{
						std::vector<fredorch_splined_data>* p_prev_splined_data_tmp;
						p_prev_splined_data_tmp = splines_storage.waitAndGetSpline(stroke_id - 1);

						if (p_prev_splined_data_tmp == nullptr)
						{
							pause_run(QString("ERROR: get_splined_data: %1 : splines_storage.waitAndGetSpline(stroke_id:%2 - 1) == nullptr")
								.arg(get_cur_video_pos_str())
								.arg(stroke_id));
							return false;
						}

						if (p_prev_splined_data_tmp->back().device_pos != set_device_pos)
						{
							need_regenerate = true;
						}
					}
				}

				if (!need_regenerate)
				{
					int set_time_start_diff = set_time - ffd.funscript_data[ffd.strokes_info[stroke_id].stroke_begin_id].first;
					int available_time = 0;
					for (int id = 0; id <= p_splined_data_tmp->size(); id++)
					{
						if ((*p_splined_data_tmp)[id].device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
						{
							int hold_dur = (*p_splined_data_tmp)[id].expected_time_to_action_end - (*p_splined_data_tmp)[id].expected_time_to_action_start;
							available_time += hold_dur - g_min_plateau_result_ms;
						}
					}

					add_info += QString("\n\tget_splined_data: pregenerated has holds: available_time:%1 vs set_time_start_diff:%2 : stroke_id:%3")
						.arg(available_time)
						.arg(set_time_start_diff)
						.arg(stroke_id);

					if (available_time >= set_time_start_diff)
					{
						add_info += QString("\n\tget_splined_data: using updated pregenerated! : stroke_id:%2").arg(stroke_id);

						int diff = set_time_start_diff;
						splined_data = *p_splined_data_tmp;
						for (int id = 0; id <= p_splined_data_tmp->size(); id++)
						{
							if (splined_data[id].device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED)
							{
								splined_data[id].expected_time_to_action_start += diff;
								splined_data[id].expected_time_to_action_end += diff;
							}
							else
							{
								splined_data[id].expected_time_to_action_start += diff;
								int res_hold_dur = splined_data[id].expected_time_to_action_end - splined_data[id].expected_time_to_action_start;
								if (res_hold_dur >= g_min_plateau_result_ms)
								{
									break;
								}
								else
								{
									diff = g_min_plateau_result_ms - res_hold_dur;
									splined_data[id].expected_time_to_action_end += diff;
								}
							}
						}
					}
					else
					{
						need_regenerate = true;
					}
				}

				if (need_regenerate)
				{
					QString error_details;
					if (!generate_fredorch_splined_funscript(ffd, ffd.strokes_info[stroke_id].stroke_begin_id,
						set_time,
						set_device_pos,
						ffd.strokes_info[stroke_id].stroke_end_id,
						g_fd, prev_max_device_pos, 1,
						g_max_segments, g_max_segments_between_plateaus, g_min_move_duration_near_plateau_planned_ms, g_min_plateau_planned_ms, g_min_stroke_duration_result_ms, g_max_hold_zone_epsilon, g_min_segment_duration_forward_ms, g_min_segment_duration_backward_ms,
						splined_data, &error_details))
					{
						pause_run(QString("ERROR: get_splined_data: generate_fredorch_splined_funscript failed: %1 : stroke_id:%2")
							.arg(get_cur_video_pos_str())
							.arg(stroke_id) + "\n----------\n" + error_details + "----------\n");
						return false;
					}
					add_info += formatString(error_details);
				}

				if (max_device_pos_changed)
				{
					if (get_splines.joinable())
					{
						get_splines.request_stop();
						get_splines.join();
					}
					splines_storage.last_ready_idx_ = stroke_id;
					get_splines = start_splines_worker(splines_storage.last_ready_idx_ + 1);
				}

				return true;
			};

			while (cur_run_stroke_id < ffd.strokes_info.size())
			{
				// if initial start
				if (g_fredorch_slots_info.cur_slot_id == -1)
				{
					add_info.clear();

					add_info += QString("\n\tinitial start : %1").arg(get_cur_video_pos_str());

					stroke_begin_id = ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id;
					stroke_end_id = ffd.strokes_info[cur_plan_stroke_id].stroke_end_id;

					double dur = (double)(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first -
						ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first);
					corr = phase_corrector.base_bias(dur);

					add_info += QString("\n\t"
						"cur_plan_stroke_id:%1 cur_video_pos:%2 stroke_funscript_begin_time:%3 stroke_funscript_end_time:%4 "
						"dev_req_start_pos_mm:%5 cur_pos_aligned_mm:%6 cur_pos_mm:%7 pos_diff_mm:%8 g_zero_pos_mm:%9 dur:%10 corr:%11")
						.arg(cur_plan_stroke_id)
						.arg(VideoTimeToStr(cur_video_pos).c_str())
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first).c_str())
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first).c_str())
						.arg(dev_req_start_pos_mm)
						.arg(cur_pos + g_zero_pos_mm)
						.arg(cur_pos)
						.arg(cur_pos + g_zero_pos_mm - dev_req_start_pos_mm)
						.arg(g_zero_pos_mm)
						.arg(dur)
						.arg(corr);

					add_info += QString("\n\tgenerate_fredorch_splined_funscript started : %1")
						.arg(get_cur_video_pos_str());

					{
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
						start_time = cur_time;
						start_video_pos = cur_video_pos;
						prev_cur_video_pos = cur_video_pos;

						if (!g_video_player_status.is_paused || (get_shifted_video_pos(cur_video_pos) != search_video_pos))
						{
							pause_run("NOTE: Video time was changed when Video Player is on pause");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}

					if ((int)((double)(ffd.funscript_data[stroke_begin_id].first - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) >
						g_fredorch_start_delay + g_fredorch_get_video_play_run_status_delay)
					{
						add_info += QString("\n\trequested target_duration for splined:%1").arg(
							ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first -
							(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first + corr));

						if (!get_splined_data(cur_plan_stroke_id, ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first + corr, splined_data))
						{
							pause_run("ERROR: get_splined_data(...) failed");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						all_splined_data.append_range(splined_data);
					}
					else
					{
						pause_run("ERROR: (ffd.funscript_data[stroke_begin_id].first - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) <= g_fredorch_start_delay + g_fredorch_get_video_play_run_status_delay");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					add_info += QString("\n\tgenerate_fredorch_splined_funscript finished : %1")
						.arg(get_cur_video_pos_str());
					cur_spline_id = 0;

					start_to_run_video_time = ffd.funscript_data[stroke_begin_id].first;

					hold_zone_spline_id = get_hold_zone_spline_id(splined_data, cur_spline_id);

					if (hold_zone_spline_id == 0)
					{
						start_to_run_video_time = splined_data[hold_zone_spline_id].expected_time_to_action_end;
						cur_spline_id = 1;
						hold_zone_spline_id = get_hold_zone_spline_id(splined_data, cur_spline_id);
					}

					if (splined_data[cur_spline_id].device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
					{
						pause_run(QString("ERROR: There is sequence of hold zones which wasn't merged in cur_run_stroke_id:%1").arg(cur_run_stroke_id));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					get_sub_splined_data(splined_data, cur_spline_id, sub_splined_data);

					if (sub_splined_data.size() == 0)
					{
						pause_run(QString("ERROR: Stroke is fully hold zone: cur_run_stroke_id:%1").arg(cur_run_stroke_id));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					if (sub_splined_data.size() > g_max_segments)
					{
						pause_run(QString("ERROR: Wrong number of splines: sub_splined_data.size():%1 > g_max_segments:%2")
							.arg(sub_splined_data.size())
							.arg(g_max_segments));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					if (cur_spline_id + sub_splined_data.size() < splined_data.size() && hold_zone_spline_id == -1)
					{
						pause_run("ERROR: cur_spline_id + sub_splined_data.size() < splined_data.size() && hold_zone_spline_id == -1");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					add_info += QString("\n\tsending data for cur_plan_stroke_id:%1 hot start ... : %2")
						.arg(cur_plan_stroke_id)
						.arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: preparing hot start";

					if (!get_fredorch_move_steps_info(sub_splined_data, g_fredorch_slots_info, fmsi))
					{
						pause_run("ERROR: get_fredorch_move_steps_info(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					if (!g_pW->fredorch_waitForPendingEchoes())
					{
						pause_run("ERROR: fredorch_waitForPendingEchoes() failed (BLE echo lost — control lost)");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					if (!make_move_to_with_fredorch_move_steps_info(fmsi, g_fredorch_slots_info, &add_info))
					{
						pause_run("ERROR: make_move_to_with_fredorch_move_steps_info(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					if (!_fredorch_LoopOn())
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					stroke_splined_data[cur_plan_stroke_id] = splined_data;
					stroke_expected_start_ms[cur_plan_stroke_id] = splined_data.front().expected_time_to_action_start;
					stroke_expected_end_ms[cur_plan_stroke_id] = splined_data.back().expected_time_to_action_end;

					dev_req_start_pos = FredorchSplinePlanner::devPosForSecond(g_fd.positions_data, ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].second, prev_max_device_pos);
					dev_req_start_pos_mm = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, dev_req_start_pos);
					stroke_expected_start_pos_mm[cur_plan_stroke_id] = dev_req_start_pos_mm;
					stroke_expected_end_pos_mm[cur_plan_stroke_id] = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, splined_data.back().device_pos);

					{
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
						start_time = cur_time;
						start_video_pos = cur_video_pos;
						prev_cur_video_pos = cur_video_pos;

						if (!g_video_player_status.is_paused || (get_shifted_video_pos(cur_video_pos) != search_video_pos))
						{
							pause_run("NOTE: Video time was changed when Video Player is on pause");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}
					int _start_video_pos = start_video_pos;

					show_cur_execution_status(QString("Ready to go!\n"));

					while (
						g_video_player_status.is_paused ||
						((int)((double)(start_to_run_video_time - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) >
							g_fredorch_start_delay + g_fredorch_get_video_play_run_status_delay) && position_was_aligned)
					{
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
						start_time = cur_time;
						start_video_pos = cur_video_pos;
						prev_cur_video_pos = cur_video_pos;

						if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions ||
							(last_play_video_filepath != g_video_player_status.video_filepath) ||
							(prev_rate != g_video_player_status.rate) ||
							(cur_video_pos < _start_video_pos) ||
							(get_shifted_video_pos(cur_video_pos) - start_to_run_video_time > 100) ||
							(g_video_player_status.is_paused && (get_shifted_video_pos(cur_video_pos) != search_video_pos)) ||
							(prev_max_device_pos != g_max_device_pos)
							)
						{
							break;
						}

						if (g_update)
						{
							show_cur_execution_status(QString("Ready to go!\n"));
						}
					}

					if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions ||
						(last_play_video_filepath != g_video_player_status.video_filepath) ||
						(g_video_player_status.rate != 1.0) ||
						(cur_video_pos < _start_video_pos) ||
						(get_shifted_video_pos(cur_video_pos) - start_to_run_video_time > 100) ||
						(g_video_player_status.is_paused && (get_shifted_video_pos(cur_video_pos) != search_video_pos)) ||
						(prev_max_device_pos != g_max_device_pos)
						)
					{
						if (g_video_player_status.is_paused && (get_shifted_video_pos(cur_video_pos) != search_video_pos))
						{
							pause_run("NOTE: Video time was changed when Video Player is on pause");
						}
						else if (cur_video_pos < _start_video_pos)
						{
							pause_run(QString("NOTE: Video time was jumped backward"));
						}
						else if (get_shifted_video_pos(cur_video_pos) - start_to_run_video_time > 100)
						{
							pause_run(QString("NOTE: Video time was jumped forward"));
						}
						else if (prev_max_device_pos != g_max_device_pos)
						{
							pause_run(QString("NOTE: Max device pos:%1 changed").arg(g_max_device_pos));
						}
						else if (g_stop_run)
						{
							pause_run(QString("NOTE: Stopping execution"));
						}
						else if (g_pause)
						{
							pause_run(QString("NOTE: Pausing execution"));
						}
						else if (g_video_freezed)
						{
							pause_run(QString("ERROR: Video Player was freezed"));
						}
						else if (g_was_change_in_use_modify_funscript_functions)
						{
							pause_run(QString("NOTE: Was changed usage of modify funscript functions (not supported now)"));
						}
						else if (last_play_video_filepath != g_video_player_status.video_filepath)
						{
							pause_run(QString("NOTE: Played video was changed"));
						}
						else if (g_video_player_status.rate != 1.0)
						{
							pause_run(QString("ERROR: Video speed rate: %1 != 1.0 (only 1.0 is supported now)")
								.arg(g_video_player_status.rate));
						}

						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					if ((int)((double)(start_to_run_video_time - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) > g_fredorch_start_delay)
					{
						int dtime = (int)((double)(start_to_run_video_time - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) - g_fredorch_start_delay;
						add_info += QString("\n\tsleeping for %1 ms ...").arg(dtime);
						event_pump_pause(dtime);

						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
						start_time = cur_time;
						start_video_pos = cur_video_pos;
						prev_cur_video_pos = cur_video_pos;
					}

					add_info += QString("\n\tIMPORTANT: Initial target cur_plan_stroke_id:%1 shifted_dstart_time:%2 real_dstart_time:%3")
						.arg(cur_plan_stroke_id)
						.arg(get_shifted_video_pos(cur_video_pos) - start_to_run_video_time)
						.arg(cur_video_pos - start_to_run_video_time);

					add_info += QString("\n\tstart! : %1").arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: start!";

					if (!_fredorch_Play())
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					cur_run_stroke_id = cur_plan_stroke_id;

					g_threaded_player_status.start(g_video_player_status, 250);

					g_runing_funscript_fredorch = true;

					add_info += QString("\n\tcur_video_time:%1 after wait for video run").arg(VideoTimeToStr(cur_video_pos).c_str());

					cur_dir = unknown;
					FredorchFramesData::clear();
					if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
					{
						pause_run("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					{
						__int64 start_time_in_ms = (start_time.QuadPart * (__int64)1000) / Frequency.QuadPart;
						__int64 frame_time_in_ms = g_delta_frame_read_time_vs_video_time + msec_video_cur_pos - g_webcam_end_to_end_latency;
						frame_video_pos = start_video_pos + (int)((double)(frame_time_in_ms - start_time_in_ms) * g_video_player_status.rate);
						frames_data_history.push_back({ cur_pos, frame_video_pos });
					}

					g_video_player_status = g_threaded_player_status.getLatestState();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
					g_actual_video_pos = cur_video_pos;

					start_to_run_video_time = -1;
					start_to_run_pos = -1;
					is_after_hold = true;
				}

				if (!make_stop_checks())
				{
					results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
					break;
				}

				cur_run_sub_splined_expected_time_to_action_start = sub_splined_data.front().expected_time_to_action_start;
				cur_run_sub_splined_expected_time_to_action_end = sub_splined_data.back().expected_time_to_action_end;

				add_info += QString("\n\ton the move cur_run_stroke_id:%1 ... : %2")
					.arg(cur_run_stroke_id)
					.arg(get_cur_video_pos_str());

				if (hold_zone_spline_id >= 0)
				{
					add_info += QString("\n\tLoop Off : %1").arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: Loop Off";

					if (!_fredorch_LoopOff())
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					start_to_run_video_time = splined_data[hold_zone_spline_id].expected_time_to_action_end;
					start_to_run_pos = splined_data[hold_zone_spline_id].device_pos;
				}

				if (hold_zone_spline_id >= 0)
				{
					if (sub_splined_data.front().expected_time_to_action_start == -1)
					{
						pause_run(QString("ERROR: sub_splined_data.front().expected_time_to_action_start == -1"));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					int sub_spline_duration = cur_run_sub_splined_expected_time_to_action_end - cur_run_sub_splined_expected_time_to_action_start;
					add_info += QString("\n\tsub_spline_duration : %1").arg(sub_spline_duration);
					if (sub_spline_duration < 0 || sub_spline_duration < g_min_move_duration_near_plateau_planned_ms)
					{
						pause_run(QString("ERROR: sub_spline_duration : %1 : hold_zone_duration < 0 || hold_zone_duration < g_min_move_duration_near_plateau_planned_ms:%2")
							.arg(sub_spline_duration)
							.arg(g_min_move_duration_near_plateau_planned_ms));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
				}

				add_info += QString("\n\tpreparing data for next move : %1").arg(get_cur_video_pos_str());
				qDebug().noquote() << "run_fredorch_funscript: preparing data for next move";

				if (hold_zone_spline_id >= 0)
				{
					get_sub_splined_data(splined_data, hold_zone_spline_id + 1, sub_splined_data);

					if (sub_splined_data.size() > 0)
					{
						cur_spline_id = hold_zone_spline_id + 1;
						hold_zone_spline_id = get_hold_zone_spline_id(splined_data, cur_spline_id);

						add_info += QString("\n\tnext move is after hold on same direction : %1").arg(get_cur_video_pos_str());
						qDebug().noquote() << "run_fredorch_funscript: next move is after hold on same direction";
					}
					else
					{
						if (hold_zone_spline_id + 1 < splined_data.size())
						{
							pause_run("ERROR: sub_splined_data.size() == 0 when hold_zone_spline_id + 1 < splined_data.size()");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}
				}
				else
				{
					if (sub_splined_data.size() > 0 && cur_spline_id + sub_splined_data.size() < splined_data.size())
					{
						pause_run("ERROR: 1: cur_spline_id + sub_splined_data.size() < splined_data.size()");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					sub_splined_data.clear();
				}

				if ((sub_splined_data.size() == 0) && (cur_plan_stroke_id < ffd.strokes_info.size() - 1))
				{
					add_info += QString("\n\tnext move is new direction : %1").arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: next move is new direction";
					cur_plan_stroke_id++;

					stroke_begin_id = ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id;
					stroke_end_id = ffd.strokes_info[cur_plan_stroke_id].stroke_end_id;
					add_info += QString("\n\t"
						"cur_plan_stroke_id:%1 stroke_funscript_begin_time:%2 stroke_funscript_end_time:%3")
						.arg(cur_plan_stroke_id)
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first).c_str())
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first).c_str());

					double next_dur_ms = (double)(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first -
						stroke_expected_end_ms[cur_run_stroke_id]);

					double finished_stroke_updated_vs_expected_end_time_dif = 0;

					if (is_after_hold)
					{
						finished_stroke_updated_vs_expected_end_time_dif = 0;
					}
					else
					{
						if (cur_run_stroke_id < first_cur_stroke_id + 1)
						{
							pause_run("ERROR: cur_run_stroke_id < first_cur_stroke_id + 1");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						if (!stroke_expected_end_ms.contains(cur_run_stroke_id - 1))
						{
							pause_run("ERROR: !stroke_expected_end_ms.contains(cur_run_stroke_id - 1)");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						if (!stroke_expected_start_ms.contains(cur_run_stroke_id - 1))
						{
							pause_run("ERROR: !stroke_expected_start_ms.contains(cur_run_stroke_id - 1)");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						if (!stroke_updated_expected_end_ms.contains(cur_run_stroke_id - 1))
						{
							pause_run("ERROR: !stroke_updated_expected_end_ms.contains(cur_run_stroke_id - 1)");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						if (!stroke_splined_data.contains(cur_run_stroke_id - 1))
						{
							pause_run("ERROR: !stroke_splined_data.contains(cur_run_stroke_id - 1)");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}

						{
							int prev_run_stroke_expected_start_ms = stroke_expected_start_ms[cur_run_stroke_id - 1];
							if (cur_run_stroke_id > first_cur_stroke_id + 1)
							{
								if (!stroke_peak_end.contains(cur_run_stroke_id - 2))
								{
									pause_run(QString("ERROR: !stroke_peak_end.contains(cur_run_stroke_id:%1 - 2)")
										.arg(cur_run_stroke_id));
									break;
								}
								prev_run_stroke_expected_start_ms = stroke_peak_end[cur_run_stroke_id - 2].max_peak_time_ms;
							}

							TurnaroundPeak peak;
							add_info += QString("\n\tSearching TurnaroundPeak ... : %1 : for stroke end with id:%2 stroke_expected_end_ms:%3 stroke_updated_expected_end_ms(shifted):%4 prev_run_stroke_expected_start_ms:%5")
								.arg(get_cur_video_pos_str())
								.arg(cur_run_stroke_id - 1)
								.arg(VideoTimeToStr(stroke_expected_end_ms[cur_run_stroke_id - 1]).c_str())
								.arg(VideoTimeToStr(stroke_updated_expected_end_ms[cur_run_stroke_id - 1]).c_str())
								.arg(VideoTimeToStr(prev_run_stroke_expected_start_ms).c_str());
							peak = find_turnaround_peak(frames_data_history, ffd.strokes_info[cur_run_stroke_id].stroke_dir, stroke_expected_end_ms[cur_run_stroke_id - 1], (stroke_expected_end_ms[cur_run_stroke_id - 1] - prev_run_stroke_expected_start_ms) / 2, &add_info);
							if (peak.detected)
							{
								if ((ffd.strokes_info[cur_run_stroke_id].stroke_dir == forward) ? peak.pos < cur_pos - g_find_turnaround_peak_noise_threshold : peak.pos > cur_pos + g_find_turnaround_peak_noise_threshold)
								{
									int old_val = stroke_updated_expected_end_ms[cur_run_stroke_id - 1];
									stroke_updated_expected_end_ms[cur_run_stroke_id - 1] = get_shifted_video_pos((peak.min_peak_time_ms + peak.max_peak_time_ms) / 2);
									add_info += QString("\n\tit looks real peak found : %1 : stroke_updated_expected_end_ms: %2=>%3 (peak.min_peak_time_ms:%4 peak.max_peak_time_ms:%5)")
										.arg(get_cur_video_pos_str())
										.arg(VideoTimeToStr(old_val).c_str())
										.arg(VideoTimeToStr(stroke_updated_expected_end_ms[cur_run_stroke_id - 1]).c_str())
										.arg(VideoTimeToStr(peak.min_peak_time_ms).c_str())
										.arg(VideoTimeToStr(peak.max_peak_time_ms).c_str());
								}
							}
							/*else
							{
								double peak_pos_aligned = peak.pos - g_zero_pos_mm;
								double segment_start_pos_mm = stroke_expected_start_pos_mm[cur_run_stroke_id - 1];
								double segment_end_pos_mm;
								int prev_run_stroke_expected_end_time_ms = stroke_expected_end_ms[cur_run_stroke_id - 1];
								int related_peak_pos_ms = prev_run_stroke_expected_end_time_ms;

								add_info += QString("\n\tcur pos aligned : %1 : peak_pos_aligned:%2 peak_pos:%3 cur_pos:%4 updated g_zero_pos_mm:%5 stroke_expected_start_pos_mm:%6 stroke_expected_end_pos_mm:%7")
									.arg(get_cur_video_pos_str())
									.arg(peak_pos_aligned)
									.arg(peak.pos)
									.arg(cur_pos)
									.arg(g_zero_pos_mm)
									.arg(stroke_expected_start_pos_mm[cur_run_stroke_id - 1])
									.arg(stroke_expected_end_pos_mm[cur_run_stroke_id - 1]);

								for (auto& fsd : stroke_splined_data[cur_run_stroke_id - 1])
								{
									segment_end_pos_mm = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, fsd.device_pos);

									if ((peak_pos_aligned >= min(segment_start_pos_mm, segment_end_pos_mm)) &&
										(peak_pos_aligned <= max(segment_start_pos_mm, segment_end_pos_mm)))
									{
										related_peak_pos_ms = fsd.expected_time_to_action_start +
											(int)(((double)(fsd.expected_time_to_action_end - fsd.expected_time_to_action_start) *
												(peak_pos_aligned - segment_start_pos_mm)) /
												(segment_end_pos_mm - segment_start_pos_mm));
										break;
									}

									segment_start_pos_mm = segment_end_pos_mm;
								}

								int peak_frame_video_pos = peak.max_peak_time_ms;
								int prev_run_stroke_updated_expected_end_time_ms = peak_frame_video_pos + (prev_run_stroke_expected_end_time_ms - related_peak_pos_ms);
								stroke_updated_expected_end_ms[cur_run_stroke_id - 1] = prev_run_stroke_updated_expected_end_time_ms;

								int prev_run_stroke_end_expected_video_time_dif = prev_run_stroke_updated_expected_end_time_ms -
									prev_run_stroke_expected_end_time_ms;

								add_info += QString(
									"\n\tprev run stroke expected video time end : %1 : prev_run_stroke_id:%2 prev_run_stroke_end_expected_video_time_dif:%3 prev_run_stroke_updated_expected_end_time_ms:%4"
									"\n\tprev_run_stroke_expected_end_time_ms:%5 peak_frame_video_pos:%6")
									.arg(get_cur_video_pos_str())
									.arg(cur_run_stroke_id - 1)
									.arg(prev_run_stroke_end_expected_video_time_dif)
									.arg(VideoTimeToStr(prev_run_stroke_updated_expected_end_time_ms).c_str())
									.arg(VideoTimeToStr(prev_run_stroke_expected_end_time_ms).c_str())
									.arg(VideoTimeToStr(peak_frame_video_pos).c_str());

								if (std::abs(prev_run_stroke_end_expected_video_time_dif) > g_max_finished_stroke_end_video_time_dif_ms)
								{
									pause_run(QString("ERROR: prev_run_stroke_id:%1 abs(prev_run_stroke_end_expected_video_time_dif:%2) > g_max_finished_stroke_end_video_time_dif_ms: %3")
										.arg(cur_run_stroke_id - 1)
										.arg(prev_run_stroke_end_expected_video_time_dif)
										.arg(g_max_finished_stroke_end_video_time_dif_ms));
									results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
									break;
								}
							}*/
						}

						int finished_stroke_expected_updated_end_video_time = stroke_updated_expected_end_ms[cur_run_stroke_id - 1];
						int finished_stroke_expected_updated_end_video_time_unshifted = finished_stroke_expected_updated_end_video_time - get_shifted_video_pos(0);
						int finished_stroke_expected_end_video_time = stroke_expected_end_ms[cur_run_stroke_id - 1];
						int finished_stroke_funscript_end_video_time = ffd.funscript_data[ffd.strokes_info[cur_run_stroke_id - 1].stroke_end_id].first;
						finished_stroke_updated_vs_expected_end_time_dif = finished_stroke_expected_updated_end_video_time -
							finished_stroke_expected_end_video_time;
						int finished_stroke_updated_not_shifted_vs_expected_end_time_dif = finished_stroke_expected_updated_end_video_time_unshifted -
							finished_stroke_expected_end_video_time;

						add_info += QString(
							"\n\tfinished_stroke_id:%1 finished_stroke_updated_vs_expected_end_time_dif:%2 finished_stroke_updated_not_shifted_vs_expected_end_time_dif:%3"
							"\n\tfinished_stroke_expected_updated_end_video_time_unshifted:%4 finished_stroke_expected_end_video_time:%5 finished_stroke_funscript_end_video_time:%6")
							.arg(cur_run_stroke_id - 1)
							.arg(finished_stroke_updated_vs_expected_end_time_dif)
							.arg(finished_stroke_updated_not_shifted_vs_expected_end_time_dif)
							.arg(VideoTimeToStr(finished_stroke_expected_updated_end_video_time_unshifted).c_str())
							.arg(VideoTimeToStr(finished_stroke_expected_end_video_time).c_str())
							.arg(VideoTimeToStr(finished_stroke_funscript_end_video_time).c_str());

						if (std::abs(finished_stroke_updated_not_shifted_vs_expected_end_time_dif) > g_max_finished_stroke_end_video_time_dif_ms)
						{
							pause_run(QString("ERROR: stroke_id:%1 abs(finished_stroke_updated_not_shifted_vs_expected_end_time_dif:%2) > g_max_finished_stroke_end_video_time_dif_ms: %3")
								.arg(cur_run_stroke_id - 1)
								.arg(finished_stroke_updated_not_shifted_vs_expected_end_time_dif)
								.arg(g_max_finished_stroke_end_video_time_dif_ms));
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}

					double corr = phase_corrector.get_corr(cur_plan_stroke_id, finished_stroke_updated_vs_expected_end_time_dif, next_dur_ms);

					add_info += QString("\n\tplan_stroke_id:%1 plan_stroke_funscript_start_video_time:%2 plan_stroke_planed_start_video_time:%3 corr:%4")
						.arg(cur_plan_stroke_id)
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first).c_str())
						.arg(VideoTimeToStr(stroke_expected_end_ms[cur_run_stroke_id]).c_str())
						.arg(corr);

					add_info += QString("\n\tplan_stroke_id:%1 requested target_duration for splined:%2 vs orig:%3")
						.arg(cur_plan_stroke_id)
						.arg(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first -
							(stroke_expected_end_ms[cur_run_stroke_id] + corr))
						.arg(ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_end_id].first -
							ffd.funscript_data[ffd.strokes_info[cur_plan_stroke_id].stroke_begin_id].first);

					add_info += QString("\n\tgenerate_fredorch_splined_funscript started : %1")
						.arg(get_cur_video_pos_str());
					if (!get_splined_data(cur_plan_stroke_id, stroke_expected_end_ms[cur_run_stroke_id] + corr, splined_data))
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					all_splined_data.append_range(splined_data);
					add_info += QString("\n\tgenerate_fredorch_splined_funscript finished : %1")
						.arg(get_cur_video_pos_str());
					cur_spline_id = 0;

					hold_zone_spline_id = get_hold_zone_spline_id(splined_data, cur_spline_id);
					if (hold_zone_spline_id == 0)
					{
						if (start_to_run_video_time == -1)
						{
							add_info += QString("\n\tLoop Off : %1").arg(get_cur_video_pos_str());
							qDebug().noquote() << "run_fredorch_funscript: Loop Off";

							if (!_fredorch_LoopOff())
							{
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}
						}
						start_to_run_video_time = splined_data[hold_zone_spline_id].expected_time_to_action_end;
						start_to_run_pos = splined_data[hold_zone_spline_id].device_pos;
						cur_spline_id = 1;
						hold_zone_spline_id = get_hold_zone_spline_id(splined_data, cur_spline_id);
					}


					if (splined_data[cur_spline_id].device_speed == FredorchSplinePlanner::DEVICE_STOP_SPEED)
					{
						pause_run(QString("ERROR: There is sequence of hold zones which wasn't merged in cur_run_stroke_id:%1").arg(cur_run_stroke_id));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					get_sub_splined_data(splined_data, cur_spline_id, sub_splined_data);

					if (sub_splined_data.size() == 0)
					{
						pause_run(QString("ERROR: Stroke is fully hold zone: cur_run_stroke_id:%1").arg(cur_run_stroke_id));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					stroke_splined_data[cur_plan_stroke_id] = splined_data;
					stroke_expected_start_ms[cur_plan_stroke_id] = splined_data.front().expected_time_to_action_start;
					stroke_expected_end_ms[cur_plan_stroke_id] = splined_data.back().expected_time_to_action_end;

					if (!stroke_splined_data.contains(cur_plan_stroke_id - 1))
					{
						pause_run("ERROR: !stroke_splined_data.contains(cur_plan_stroke_id - 1)");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					dev_req_start_pos = stroke_splined_data[cur_plan_stroke_id - 1].back().device_pos;
					dev_req_start_pos_mm = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, dev_req_start_pos);
					stroke_expected_start_pos_mm[cur_plan_stroke_id] = dev_req_start_pos_mm;
					stroke_expected_end_pos_mm[cur_plan_stroke_id] = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, splined_data.back().device_pos);
				}

				// current move doesn't end with hold zone
				if ((start_to_run_video_time == -1) && (sub_splined_data.size() != 0))
				{
					add_info += QString("\n\tsending data for next move with cur_plan_stroke_id:%1 : %2")
						.arg(cur_plan_stroke_id)
						.arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: sending data for next move";

					if (!get_fredorch_move_steps_info(sub_splined_data, g_fredorch_slots_info, fmsi))
					{
						pause_run("ERROR: get_fredorch_move_steps_info(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					if (!make_move_to_with_fredorch_move_steps_info(fmsi, g_fredorch_slots_info, &add_info))
					{
						pause_run("ERROR: make_move_to_with_fredorch_move_steps_info(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
				}

				// current move should end with hold zone
				if (start_to_run_video_time > 0)
				{
					add_info += QString("\n\tmaking clean slots before hold zone : %1").arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: making clean slots befor hold zone";

					if (!get_fredorch_clean_steps_info_befor_hold_zone(g_fredorch_slots_info, fmsi))
					{
						pause_run("ERROR: get_fredorch_clean_steps_info_befor_hold_zone(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					if (!make_move_to_with_fredorch_move_steps_info(fmsi, g_fredorch_slots_info, &add_info))
					{
						pause_run("ERROR: make_move_to_with_fredorch_move_steps_info(...) failed");
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					int hold_zone_duration = start_to_run_video_time - cur_run_sub_splined_expected_time_to_action_end;
					add_info += QString("\n\thold zone duration : %1").arg(hold_zone_duration);
					if (hold_zone_duration < 0 || hold_zone_duration < g_min_plateau_result_ms)
					{
						pause_run(QString("ERROR: hold_zone_duration:%1 : hold_zone_duration < 0 || hold_zone_duration < g_min_plateau_result_ms").arg(hold_zone_duration));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					add_info += QString("\n\twaiting hold zone start ... : %1 : cur_run_stroke_part_should_end_at:%2")
						.arg(get_cur_video_pos_str())
						.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_end).c_str());
					qDebug().noquote() << "run_fredorch_funscript: waiting hold zone start ...";

					while ((int)((double)(cur_run_sub_splined_expected_time_to_action_end + g_delta_move_end_wait - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) > 0)
					{
						if (!get_all_latest_states())
						{
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}

					if (!make_stop_checks())
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					add_info += QString("\n\thold zone started : %1 : cur_run_stroke_part_should_end_at:%2")
						.arg(get_cur_video_pos_str())
						.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_end).c_str());
					qDebug().noquote() << "run_fredorch_funscript: hold zone started";

					if (sub_splined_data.size() > 0)
					{
						add_info += QString("\n\tsending data for next move with cur_plan_stroke_id:%1 : %2")
							.arg(cur_plan_stroke_id)
							.arg(get_cur_video_pos_str());
						qDebug().noquote() << "run_fredorch_funscript: sending data for next move";

						if (!get_fredorch_move_steps_info(sub_splined_data, g_fredorch_slots_info, fmsi, true))
						{
							pause_run("ERROR: get_fredorch_move_steps_info(...) failed");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						if (!make_move_to_with_fredorch_move_steps_info(fmsi, g_fredorch_slots_info, &add_info))
						{
							pause_run("ERROR: make_move_to_with_fredorch_move_steps_info(...) failed");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}

						cur_run_sub_splined_expected_time_to_action_start = sub_splined_data.front().expected_time_to_action_start;
						cur_run_sub_splined_expected_time_to_action_end = sub_splined_data.back().expected_time_to_action_end;
					}

					if ((cur_run_stroke_id > first_cur_stroke_id) && (!stroke_peak_end.contains(cur_run_stroke_id - 1)))
					{
						int prev_run_stroke_expected_start_ms = stroke_expected_start_ms[cur_run_stroke_id - 1];
						if (cur_run_stroke_id > first_cur_stroke_id + 1)
						{
							if (!stroke_peak_end.contains(cur_run_stroke_id - 2))
							{
								pause_run(QString("ERROR: !stroke_peak_end.contains(cur_run_stroke_id:%1 - 2)")
									.arg(cur_run_stroke_id));
								break;
							}
							prev_run_stroke_expected_start_ms = stroke_peak_end[cur_run_stroke_id - 2].max_peak_time_ms;
						}

						TurnaroundPeak peak;
						add_info += QString("\n\tSearching TurnaroundPeak ... : %1 : for stroke end with id:%2 stroke_expected_end_ms:%3 prev_run_stroke_expected_start_ms:%4")
							.arg(get_cur_video_pos_str())
							.arg(cur_run_stroke_id - 1)
							.arg(VideoTimeToStr(stroke_expected_end_ms[cur_run_stroke_id - 1]).c_str())
							.arg(VideoTimeToStr(prev_run_stroke_expected_start_ms).c_str());
						peak = find_turnaround_peak(frames_data_history, ffd.strokes_info[cur_run_stroke_id].stroke_dir, stroke_expected_end_ms[cur_run_stroke_id - 1], (stroke_expected_end_ms[cur_run_stroke_id - 1] - prev_run_stroke_expected_start_ms) / 2, &add_info);
						if (!peak.detected)
						{
							pause_run("ERROR: find_turnaround_peak(...) failed");
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
						stroke_peak_end[cur_run_stroke_id - 1] = peak;
					}

					add_info += QString("\n\twaiting hold zone end ... : %1 : next_run_video_time:%2")
						.arg(get_cur_video_pos_str())
						.arg(VideoTimeToStr(start_to_run_video_time).c_str());
					qDebug().noquote() << "run_fredorch_funscript: waiting hold zone end ...";

					int dt_wait = 0;
					if (sub_splined_data.size() == 0)
					{
						// final stroke wait
						dt_wait = g_delta_move_end_wait + dt_final_stroke_wait;
					}

					while ((int)((double)(start_to_run_video_time + dt_wait - get_shifted_video_pos(cur_video_pos)) / g_video_player_status.rate) >
						g_fredorch_start_delay)
					{
						if (!get_all_latest_states())
						{
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}

					if (!make_stop_checks())
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					add_info += QString("\n\thold zone ended : %1 : next_run_video_time:%2")
						.arg(get_cur_video_pos_str())
						.arg(VideoTimeToStr(start_to_run_video_time).c_str());
					qDebug().noquote() << "run_fredorch_funscript: hold zone ended";

					if (sub_splined_data.size() == 0)
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					double start_to_run_pos_mm = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, start_to_run_pos);
					double diff = std::abs((cur_pos - g_zero_pos_mm) - start_to_run_pos_mm);

					add_info += QString("\n\tabs((cur_pos:%1 - g_zero_pos_mm:%2) - start_to_run_pos_mm:%3(start_to_run_pos:%4)):%5 vs g_max_pos_diff_on_single_move_mm:%6")
						.arg(cur_pos)
						.arg(g_zero_pos_mm)
						.arg(start_to_run_pos_mm)
						.arg(start_to_run_pos)
						.arg(diff)
						.arg(g_max_pos_diff_on_single_move_mm);

					if (diff > g_max_pos_diff_on_single_move_mm)
					{
						pause_run(QString("ERROR: abs((cur_pos:%1 - g_zero_pos_mm:%2) - start_to_run_pos_mm:%3(start_to_run_pos:%4)):%5 > g_max_pos_diff_on_single_move_mm:%6")
							.arg(cur_pos)
							.arg(g_zero_pos_mm)
							.arg(start_to_run_pos_mm)
							.arg(start_to_run_pos)
							.arg(diff)
							.arg(g_max_pos_diff_on_single_move_mm));
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}

					add_info += QString("\n\tmaking Loop On : %1").arg(get_cur_video_pos_str());
					qDebug().noquote() << "run_fredorch_funscript: making Loop On";

					if (!_fredorch_LoopOn())
					{
						results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
						break;
					}
					start_to_run_video_time = -1;
					start_to_run_pos = -1;
					is_after_hold = true;
					cur_dir = unknown;
					FredorchFramesData::clear();
				}
				else
				{
					is_after_hold = false;
				}

				hold_zone_spline_id = get_hold_zone_spline_id(splined_data, cur_spline_id);

				if (!make_stop_checks())
				{
					results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
					break;
				}

				if ( (cur_run_stroke_id != cur_plan_stroke_id) || ((hold_zone_spline_id == -1) && (cur_run_stroke_id == ffd.strokes_info.size() - 1)) )
				{
					if ((!is_after_hold) || ((hold_zone_spline_id == -1) && (cur_run_stroke_id == ffd.strokes_info.size() - 1)))
					{
						int start_time_offset = 0;
						if (stroke_updated_expected_end_ms.contains(cur_run_stroke_id - 1))
						{
							start_time_offset = stroke_updated_expected_end_ms[cur_run_stroke_id - 1] - stroke_expected_start_ms[cur_run_stroke_id];
						}

						add_info += QString("\n\twaiting move part ... : %1 : "
							"cur_run_sub_splined_expected_time_to_action_start:%2 cur_run_sub_splined_expected_time_to_action_end:%3 start_time_offset:%4 "
							"cur_run_funscript_expected_time_to_action_end:%5 stroke_expected_start_ms:%6 stroke_expected_end_ms:%7")
							.arg(get_cur_video_pos_str())
							.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_start).c_str())
							.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_end).c_str())
							.arg(start_time_offset)
							.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_run_stroke_id].stroke_end_id].first).c_str())
							.arg(VideoTimeToStr(stroke_expected_start_ms[cur_run_stroke_id]).c_str())
							.arg(VideoTimeToStr(stroke_expected_end_ms[cur_run_stroke_id]).c_str());
						qDebug().noquote() << "run_fredorch_funscript: waiting move part ...";

						while ( (get_shifted_video_pos(cur_video_pos) < start_time_offset + ((cur_run_sub_splined_expected_time_to_action_start + cur_run_sub_splined_expected_time_to_action_end) / 2)) ||
							( (get_shifted_video_pos(cur_video_pos) - (cur_run_sub_splined_expected_time_to_action_start + start_time_offset) < g_min_stroke_wait_from_start_ms) &&
								(get_shifted_video_pos(cur_video_pos) < cur_run_sub_splined_expected_time_to_action_end + start_time_offset) ) ||
							(get_shifted_video_pos(cur_video_pos) < cur_run_sub_splined_expected_time_to_action_end + start_time_offset - g_max_stroke_delay_until_the_end_ms) ||
							(get_shifted_video_pos(frame_video_pos) < cur_run_sub_splined_expected_time_to_action_start + start_time_offset) )
						{
							if (!get_all_latest_states())
							{
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}

							if (get_shifted_video_pos(frame_video_pos) >= cur_run_sub_splined_expected_time_to_action_start + start_time_offset + g_min_time_offset_from_expected_time_to_action_start_ms_for_dir_check)
							{
								if ( (cur_dir != ffd.strokes_info[cur_run_stroke_id].stroke_dir) && (cur_dir != unknown) )
								{
									add_info += QString("\n\tmove part ended : %1 : due to direction changed, last frame_video_pos:%2 cur_dir:%3")
										.arg(get_cur_video_pos_str())
										.arg(VideoTimeToStr(frame_video_pos).c_str())
										.arg((int)cur_dir);
									break;
								}
							}
						}

						add_info += QString("\n\tmove part ended : %1 : cur_run_sub_splined_expected_time_to_action_start:%2 cur_run_sub_splined_expected_time_to_action_end:%3 cur_run_funscript_expected_time_to_action_end:%4")
							.arg(get_cur_video_pos_str())
							.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_start).c_str())
							.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_end).c_str())
							.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[cur_run_stroke_id].stroke_end_id].first).c_str());
						qDebug().noquote() << "run_fredorch_funscript: move part ended";

						if (cur_run_stroke_id == ffd.strokes_info.size() - 1)
						{
							if (!_fredorch_LoopOff())
							{
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}
						}

						if (cur_run_stroke_id > first_cur_stroke_id)
						{
							int prev_run_stroke_expected_start_ms = stroke_expected_start_ms[cur_run_stroke_id - 1];
							if (cur_run_stroke_id > first_cur_stroke_id + 1)
							{
								if (!stroke_peak_end.contains(cur_run_stroke_id - 2))
								{
									pause_run(QString("ERROR: !stroke_peak_end.contains(cur_run_stroke_id:%1 - 2)")
										.arg(cur_run_stroke_id));
									break;
								}
								prev_run_stroke_expected_start_ms = stroke_peak_end[cur_run_stroke_id - 2].max_peak_time_ms;
							}


							TurnaroundPeak peak;
							peak = find_turnaround_peak(frames_data_history, ffd.strokes_info[cur_run_stroke_id].stroke_dir, stroke_expected_end_ms[cur_run_stroke_id - 1], (stroke_expected_end_ms[cur_run_stroke_id - 1] - prev_run_stroke_expected_start_ms) / 2, &add_info);
							if (!peak.detected)
							{
								pause_run("ERROR: find_turnaround_peak(...) failed");
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}
							stroke_peak_end[cur_run_stroke_id - 1] = peak;
							double pos_diff = (peak.pos - g_zero_pos_mm) - stroke_expected_start_pos_mm[cur_run_stroke_id];

							add_info += QString("\n\tcur run stroke start pos : %1 : pos_diff:%2 g_zero_pos_mm:%3 peak.pos:%4 "
								"stroke_expected_start_pos_mm:%5 stroke_expected_start_ms:%6 prev_run_stroke_expected_start_ms:%7 min_peak_time_ms:%8 max_peak_time_ms:%9")
								.arg(get_cur_video_pos_str())
								.arg(pos_diff)
								.arg(g_zero_pos_mm)
								.arg(peak.pos)
								.arg(stroke_expected_start_pos_mm[cur_run_stroke_id])
								.arg(VideoTimeToStr(stroke_expected_start_ms[cur_run_stroke_id]).c_str())
								.arg(VideoTimeToStr(prev_run_stroke_expected_start_ms).c_str())
								.arg(VideoTimeToStr(peak.min_peak_time_ms).c_str())
								.arg(VideoTimeToStr(peak.max_peak_time_ms).c_str());

							if (std::abs(pos_diff) > g_max_pos_diff_on_single_move_mm)
							{
								pause_run(QString("ERROR: cur run stroke:%1 : start abs(pos_diff:%2) > g_max_pos_diff_on_single_move_mm:%3")
									.arg(cur_run_stroke_id)
									.arg(pos_diff)
									.arg(g_max_pos_diff_on_single_move_mm));
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}
							else
							{
								g_zero_pos_mm += pos_diff;
							}

							if ((!stroke_splined_data.contains(cur_run_stroke_id-1)) || (!stroke_splined_data.contains(cur_run_stroke_id)))
							{
								pause_run(QString("ERROR: cur_run_stroke_id:%1 : !stroke_splined_data.contains(cur_run_stroke_id-1) || !stroke_splined_data.contains(cur_run_stroke_id)")
									.arg(cur_run_stroke_id));
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}

							if ((stroke_splined_data[cur_run_stroke_id - 1].back().device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED) &&
								(stroke_splined_data[cur_run_stroke_id].front().device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED))
							{
								start_time_offset = get_shifted_video_pos((peak.min_peak_time_ms + peak.max_peak_time_ms) / 2) - stroke_expected_start_ms[cur_run_stroke_id];
							}
						}

						double cur_pos_aligned = cur_pos - g_zero_pos_mm;
						double segment_start_pos_mm = stroke_expected_start_pos_mm[cur_run_stroke_id];
						double segment_end_pos_mm;
						int related_cur_pos_ms = -1;

						add_info += QString("\n\tcur pos aligned : %1 : cur_pos_aligned:%2 cur_pos:%3 updated g_zero_pos_mm:%4 stroke_expected_start_pos_mm:%5 stroke_expected_end_pos_mm:%6")
							.arg(get_cur_video_pos_str())
							.arg(cur_pos_aligned)
							.arg(cur_pos)
							.arg(g_zero_pos_mm)
							.arg(stroke_expected_start_pos_mm[cur_run_stroke_id])
							.arg(stroke_expected_end_pos_mm[cur_run_stroke_id]);

						for (auto &fsd: stroke_splined_data[cur_run_stroke_id])
						{
							segment_end_pos_mm = FredorchSplinePlanner::mmForDevPos(g_fd.positions_data, fsd.device_pos);

							if  ( (cur_pos_aligned >= min(segment_start_pos_mm, segment_end_pos_mm)) &&
									(cur_pos_aligned <= max(segment_start_pos_mm, segment_end_pos_mm)) )
							{
								related_cur_pos_ms = fsd.expected_time_to_action_start +
									(int)(((double)(fsd.expected_time_to_action_end - fsd.expected_time_to_action_start) *
									(cur_pos_aligned - segment_start_pos_mm)) /
									(segment_end_pos_mm - segment_start_pos_mm));
								break;
							}

							segment_start_pos_mm = segment_end_pos_mm;
						}

						if (related_cur_pos_ms == -1)
						{
							if (std::abs(stroke_expected_end_pos_mm[cur_run_stroke_id] - cur_pos_aligned) < 5.0)
							{
								related_cur_pos_ms = stroke_expected_end_ms[cur_run_stroke_id];
							}
							else
							{
								pause_run(QString("ERROR: failed to get related_cur_pos_ms : cur_pos:%1 cur_pos_aligned:%2 updated g_zero_pos_mm:%3\n"
									"stroke_expected_start_pos_mm:%4 stroke_expected_end_pos_mm:%5")
									.arg(cur_pos)
									.arg(cur_pos_aligned)
									.arg(g_zero_pos_mm)
									.arg(stroke_expected_start_pos_mm[cur_run_stroke_id])
									.arg(stroke_expected_end_pos_mm[cur_run_stroke_id]));
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}
						}

						int cur_run_stroke_expected_end_time_ms = stroke_expected_end_ms[cur_run_stroke_id];
						int last_frame_video_pos = frames_data_history.back().video_pos_in_ms;
						int cur_run_stroke_updated_expected_end_time_ms = get_shifted_video_pos(last_frame_video_pos) + (cur_run_stroke_expected_end_time_ms - related_cur_pos_ms);
						int cur_run_stroke_updated_expected_end_time_ms_not_shifted = last_frame_video_pos + (cur_run_stroke_expected_end_time_ms - related_cur_pos_ms);
						stroke_updated_expected_end_ms[cur_run_stroke_id] = cur_run_stroke_updated_expected_end_time_ms;

						int updated_not_shifted_vs_expected_time_dif = cur_run_stroke_updated_expected_end_time_ms_not_shifted -
							cur_run_stroke_expected_end_time_ms;

						add_info += QString(
							"\n\tcur run stroke expected video time end : %1 : cur_run_stroke_id:%2 cur_run_stroke_updated_expected_end_time_ms_not_shifted:%3 "
							"last_frame_video_pos:%4 vs cur_run_stroke_expected_end_time_ms:%5 updated_not_shifted_vs_expected_time_dif:%6")
							.arg(get_cur_video_pos_str())
							.arg(cur_run_stroke_id)
							.arg(VideoTimeToStr(cur_run_stroke_updated_expected_end_time_ms_not_shifted).c_str())
							.arg(VideoTimeToStr(last_frame_video_pos).c_str())
							.arg(VideoTimeToStr(cur_run_stroke_expected_end_time_ms).c_str())
							.arg(updated_not_shifted_vs_expected_time_dif);

						if (std::abs(updated_not_shifted_vs_expected_time_dif) > g_max_finished_stroke_end_video_time_dif_ms)
						{
							pause_run(QString("ERROR: cur_run_stroke_id:%1 abs(updated_not_shifted_vs_expected_time_dif:%2) > g_max_finished_stroke_end_video_time_dif_ms: %3")
								.arg(cur_run_stroke_id)
								.arg(updated_not_shifted_vs_expected_time_dif)
								.arg(g_max_finished_stroke_end_video_time_dif_ms));
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}

						int max_peak_diff = 0;
						{
							for (const auto& [stroke_id, peak] : stroke_peak_end)
							{
								if (!stroke_peak_diff_vs_expected.contains(stroke_id))
								{
									if ((!stroke_splined_data.contains(stroke_id)) || (!stroke_splined_data.contains(stroke_id + 1)))
									{
										pause_run(QString("ERROR: cur_run_stroke_id:%1 : !stroke_splined_data.contains(stroke_id:%2):%3 || !stroke_splined_data.contains(stroke_id + 1):%4")
											.arg(cur_run_stroke_id)
											.arg(stroke_id)
											.arg(!stroke_splined_data.contains(stroke_id))
											.arg(!stroke_splined_data.contains(stroke_id + 1)));
										results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
										break;
									}

									if ((stroke_splined_data[stroke_id].back().device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED) &&
										(stroke_splined_data[stroke_id + 1].front().device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED) &&
										(stroke_splined_data[stroke_id].back().device_speed > 2))
									{
										int _stroke_updated_expected_end_ms = stroke_updated_expected_end_ms[stroke_id];
										int _stroke_real_end_ms = (peak.min_peak_time_ms + peak.max_peak_time_ms) / 2;
										int _stroke_peak_diff_vs_updated_expected = get_shifted_video_pos(_stroke_real_end_ms) - _stroke_updated_expected_end_ms;
										int _stroke_peak_diff_vs_expected = _stroke_real_end_ms - stroke_expected_end_ms[stroke_id];
										add_info += QString(
											"\n\tstroke_id:%1 _stroke_peak_diff_vs_updated_expected:%2 _stroke_peak_diff_vs_expected:%3 device_speed:%4 "
											"_stroke_updated_expected_end_ms:%5 stroke_expected_end_ms:%6 _stroke_real_end_ms:%7")
											.arg(stroke_id)
											.arg(_stroke_peak_diff_vs_updated_expected)
											.arg(_stroke_peak_diff_vs_expected)
											.arg(stroke_splined_data[stroke_id].back().device_speed)
											.arg(VideoTimeToStr(_stroke_updated_expected_end_ms).c_str())
											.arg(VideoTimeToStr(stroke_expected_end_ms[stroke_id]).c_str())
											.arg(VideoTimeToStr(_stroke_real_end_ms).c_str());
										stroke_peak_diff_vs_expected[stroke_id] = _stroke_peak_diff_vs_expected;
									}
									else
									{
										stroke_peak_diff_vs_expected[stroke_id] = 0;
									}
								}

								int _stroke_peak_diff_vs_expected = stroke_peak_diff_vs_expected[stroke_id];
								if (std::abs(_stroke_peak_diff_vs_expected) > max_peak_diff)
								{
									max_peak_diff = std::abs(_stroke_peak_diff_vs_expected);
								}
							}
						}

						add_info += QString("\n\tmax peak diff : %1 : max_peak_diff:%2")
							.arg(get_cur_video_pos_str())
							.arg(max_peak_diff);

						int dt_wait = g_delta_move_end_wait; // max(max_peak_diff + g_max_peak_diff_add_dt_wait, g_delta_move_end_wait);
						if (cur_run_stroke_id == ffd.strokes_info.size() - 1)
						{
							// final stroke wait
							dt_wait += dt_final_stroke_wait;
						}

						int next_move_dur = -1;
						int next_plan_move_dur = -1;
						int next_plan_req_slots = 0;

						if ((cur_run_stroke_id < ffd.strokes_info.size() - 1) && (sub_splined_data.size() > 0))
						{
							int next_move_speed = sub_splined_data.front().device_speed;
							if (stroke_splined_data[cur_run_stroke_id].back().device_speed <= 6 && next_move_speed <= 6)
							{
								if (cur_run_stroke_expected_end_time_ms > cur_run_stroke_updated_expected_end_time_ms_not_shifted)
								{
									int ddt = cur_run_stroke_expected_end_time_ms - cur_run_stroke_updated_expected_end_time_ms_not_shifted;
									dt_wait += ddt;
									add_info += QString(
										"\n\tcur_run_stroke_id:%1 device_speed == %2 cur_run_stroke_expected_end_time_ms:%3 > cur_run_stroke_updated_expected_end_time_ms_not_shifted:%4 dt_wait += %5")
										.arg(cur_run_stroke_id)
										.arg(stroke_splined_data[cur_run_stroke_id].back().device_speed)
										.arg(VideoTimeToStr(cur_run_stroke_expected_end_time_ms).c_str())
										.arg(VideoTimeToStr(cur_run_stroke_updated_expected_end_time_ms_not_shifted).c_str())
										.arg(ddt);
								}
							}
						}

						if ( (cur_run_stroke_id < ffd.strokes_info.size() - 1) && (hold_zone_spline_id > 0) && (sub_splined_data.size() > 0) )
						{
							next_move_dur = sub_splined_data.back().expected_time_to_action_end - sub_splined_data.front().expected_time_to_action_start;
							int ddt = max(0, (next_move_dur / 3) - g_delta_move_end_wait);
							dt_wait += ddt;
							add_info += QString(
								"\n\tcur_run_stroke_id:%1 next move with hold zone: next_move_dur:%2 dt_wait += %3")
								.arg(cur_run_stroke_id)
								.arg(next_move_dur)
								.arg(ddt);
						}
						else if ( (cur_run_stroke_id < ffd.strokes_info.size() - 1) && (hold_zone_spline_id == -1) && (sub_splined_data.size() > 0) )
						{
							next_move_dur = sub_splined_data.back().expected_time_to_action_end - sub_splined_data.front().expected_time_to_action_start;

							if (cur_run_stroke_id < ffd.strokes_info.size() - 2)
							{
								add_info += QString("\n\tget data from splines_storage started : %1")
									.arg(get_cur_video_pos_str());
								std::vector<fredorch_splined_data> sub_splined_data_tmp;
								std::vector<fredorch_splined_data>* p_splined_data_tmp;
								p_splined_data_tmp = splines_storage.waitAndGetSpline(cur_run_stroke_id + 2);
								if (p_splined_data_tmp == nullptr)
								{
									add_info += QString("\n\tsplines_storage.waitAndGetSpline(...) failed: %1")
										.arg(get_cur_video_pos_str());
									results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
									break;
								}
								add_info += QString("\n\tget data from splines_storage finished : %1")
									.arg(get_cur_video_pos_str());

								if (p_splined_data_tmp->front().device_speed != FredorchSplinePlanner::DEVICE_STOP_SPEED)
								{
									get_sub_splined_data(*p_splined_data_tmp, 0, sub_splined_data_tmp);
									next_plan_move_dur = sub_splined_data_tmp.back().expected_time_to_action_end - sub_splined_data_tmp.front().expected_time_to_action_start;
									int min_segment_duration_ms = (sub_splined_data_tmp.back().device_pos > sub_splined_data_tmp.front().device_pos) ? g_min_segment_duration_forward_ms : g_min_segment_duration_backward_ms;

									next_plan_req_slots = (int)(min((int)(next_plan_move_dur / min_segment_duration_ms), g_max_segments) + 1) / 2;

									if (next_move_dur > next_plan_req_slots * g_min_time_reserve_for_set_single_slot)
									{
										dt_wait = max(dt_wait, min(min(next_move_dur - (next_plan_req_slots * g_min_time_reserve_for_set_single_slot), 200), next_move_dur/2));
									}

									add_info += QString("\n\tnext_move_dur:%1 next_plan_move_dur:%2 min_segment_duration_ms:%3 next_plan_req_slots:%4 dt_wait:%5"
									"\n\t...(next_move_dur - (next_plan_req_slots * g_min_time_reserve_for_set_single_slot)) == %6")
										.arg(next_move_dur)
										.arg(next_plan_move_dur)
										.arg(min_segment_duration_ms)
										.arg(next_plan_req_slots)
										.arg(dt_wait)
										.arg(next_move_dur - (next_plan_req_slots * g_min_time_reserve_for_set_single_slot));
								}
								else
								{
									add_info += QString("\n\tstroke with id: cur_run_stroke_id + 2 has hold zone");
								}
							}
							else
							{
								dt_wait = max(dt_wait, min(next_move_dur/2, 200));
							}
						}

						add_info += QString(
							"\n\twaiting move end time ... : %1 : cur_run_stroke_id:%2 max_peak_diff:%3 dt_wait:%4 "
							"next_move_dur:%5 next_plan_move_dur:%6 next_plan_req_slots:%7 "
							"cur_run_stroke_updated_expected_end_time_ms_not_shifted:%8 cur_run_stroke_expected_end_time_ms:%9 "
							"cur_run_sub_splined_expected_time_to_action_start:%10 start_time_offset:%11")
							.arg(get_cur_video_pos_str())
							.arg(cur_run_stroke_id)
							.arg(max_peak_diff)
							.arg(dt_wait)
							.arg(next_move_dur)
							.arg(next_plan_move_dur)
							.arg(next_plan_req_slots)
							.arg(VideoTimeToStr(cur_run_stroke_updated_expected_end_time_ms_not_shifted).c_str())
							.arg(VideoTimeToStr(cur_run_stroke_expected_end_time_ms).c_str())
							.arg(VideoTimeToStr(cur_run_sub_splined_expected_time_to_action_start).c_str())
							.arg(start_time_offset);
						qDebug().noquote() << "run_fredorch_funscript: waiting move end time ...";

						if (max_peak_diff > g_max_peak_diff_err)
						{
							pause_run(QString("ERROR: cur_run_stroke_id:%1 : max_peak_diff:%2 > g_max_peak_diff_err:%3")
								.arg(cur_run_stroke_id)
								.arg(max_peak_diff)
								.arg(g_max_peak_diff_err));
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}

						while (get_shifted_video_pos(cur_video_pos) < cur_run_stroke_updated_expected_end_time_ms + dt_wait)
						{
							if (!get_all_latest_states())
							{
								results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
								break;
							}

							if (get_shifted_video_pos(frame_video_pos) >= cur_run_sub_splined_expected_time_to_action_start + start_time_offset + g_min_time_offset_from_expected_time_to_action_start_ms_for_dir_check)
							{
								if ((cur_dir != ffd.strokes_info[cur_run_stroke_id].stroke_dir) && (cur_dir != unknown))
								{
									add_info += QString("\n\tmove ended : %1 : due to direction changed, last frame_video_pos:%2 cur_dir:%3")
										.arg(get_cur_video_pos_str())
										.arg(VideoTimeToStr(frame_video_pos).c_str())
										.arg((int)cur_dir);
									break;
								}
							}
						}

						add_info += QString("\n\tmove ended : %1")
							.arg(get_cur_video_pos_str());
						qDebug().noquote() << "run_fredorch_funscript: move ended";

						if (!make_stop_checks())
						{
							results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
							break;
						}
					}

					results[cur_run_stroke_id - first_cur_stroke_id].add_info = add_info;
					add_info.clear();

					if (cur_run_stroke_id == ffd.strokes_info.size() - 1)
					{
						break;
					}

					cur_run_stroke_id = cur_plan_stroke_id;
				}
			}

			_fredorch_Pause();
			_fredorch_LoopOff();

			get_splines.request_stop();
			g_threaded_player_status.stop();

			if (all_splined_data.size() > 0 && frames_data_history.size() > 0)
			{
				QFileInfo info(funscript_fname);
				save_frames_data_history_funscript(g_root_dir + "\\res_data\\" + info.completeBaseName() + ".res.funscript", frames_data_history, g_fd);
				save_splined_funscript(g_root_dir + "\\res_data\\" + info.completeBaseName() + ".splined.funscript", all_splined_data,
					ffd.funscript_data[ffd.strokes_info[first_cur_stroke_id].stroke_begin_id].first,
					start_strokes_device_pos,
					g_fd);
				save_splined_data_csv(g_root_dir + "\\res_data\\" + info.completeBaseName() + ".splined_data.csv", all_splined_data);
			}

			QString result_str;
			for (int i = 0; i < ffd.strokes_info.size() - first_cur_stroke_id; i++)
			{
				if (results[i].add_info.size() > 0)
				{
					result_str += QString("\n[cur_run_stroke_id:%1 start_time:%2 end_time:%3]%4")
						.arg(first_cur_stroke_id + i)
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[first_cur_stroke_id + i].stroke_begin_id].first).c_str())
						.arg(VideoTimeToStr(ffd.funscript_data[ffd.strokes_info[first_cur_stroke_id + i].stroke_end_id].first).c_str())
						.arg(results[i].add_info);
				}
			}

			g_results_file_data += QString(
				"\n\nvideo_name:%1 start_t:%2[%3 msec]\n"
				"video_speed_rate:%4\n"
				"start_info:%5"
				"%6")
				.arg(start_video_name)
				.arg(VideoTimeToStr(start_video_pos).c_str())
				.arg(start_video_pos)
				.arg(g_video_player_status.rate)
				.arg(start_info)
				.arg(result_str);

			if (p_save_results)
			{
				p_save_results->join();
				delete p_save_results;
				p_save_results = NULL;
			}

			p_save_results = new std::thread([results_file_path = g_results_file_path, results_file_data = g_results_file_data] {
				save_results_file_data(results_file_path, results_file_data);
				});

			g_results_file_data.clear();
		}
	}
	catch (const HardwareException& e) {
		error_msg(QString("Caught Hardware Exception: %1").arg(e.toQString()));
	}
	catch (const std::exception& e) {
		// Get the stack trace saved from VEH for the current thread
		QString trace = QString::fromStdString(ExceptionTraceManager::last_cpp_trace);

		error_msg(QString("Caught C++ Exception: %1\nStack Trace:\n%2")
			.arg(e.what())
			.arg(trace));
	}
	catch (...) {
		error_msg(QString("Caught Unknown Exception"));
	}

	RemoveVectoredExceptionHandler(vehHandle);

	if (p_save_results)
	{
		p_save_results->join();
		delete p_save_results;
		p_save_results = NULL;
	}

	if (g_results_file_data.length() > 0)
	{
		save_results_file_data(g_results_file_path, g_results_file_data);
	}

	if (g_update)
	{
		std::lock_guard lk(g_update_mutex);
		g_update = false;
		g_update_cvar.notify_all();
	}

	g_threaded_player_status.stop();
	g_video_player_status = g_threaded_player_status.make_video_player_status();
	if ((g_video_player_status.video_filepath.size() != 0) && (!g_video_player_status.is_paused))
	{
		g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
	}

	g_threaded_player_status.disconnect_from_player();

	return cleanup();
}

//---------------------------------------------------------------

void run_funscript()
{
	g_results_file_path = g_root_dir + "\\res_data\\!results_" + get_cur_time_str() + ".txt";
	g_results_file_data.clear();
	QString funscript_fname, last_load_funscript_fname, last_load_funscript_video_filepath;
	double d_cur_from_search_start_pos, d_exp_from_search_start_pos, cur_pos, search_start_pos;
	__int64 msec_video_cur_pos, msec_video_prev_pos;
	double dt = 0, dmove = 0;
	double abs_cur_pos = 0.0, abs_prev_pos = 0.0;
	double exp_abs_cur_pos = 0.0;
	double dpos;
	double cur_speed, prev_cur_speed = 0, action_start_speed;
	int start_video_pos, cur_video_pos = 0;

	double prev_rate = 1;
	QString last_play_video_filepath;
	std::vector<QPair<int, double>> funscript_data_maped_full;
	bool get_res = true;
	double cur_set_hismith_speed = 0;
	int res;

	std::thread* p_save_results = NULL;

	LARGE_INTEGER start_time, cur_time, prev_time, set_hismith_speed_time, prev_set_hismith_speed_time, Frequency;
	LARGE_INTEGER prev_vp_st_poll_time;
	QueryPerformanceFrequency(&Frequency);

	//-----------------------------------------------------
	// Connecting to Hismith
	// NOTE: At first start: intiface central

	show_msg("Connecting to Hismith...", 120000, MessageType::Clean);

	if (!connect_to_hismith())
	{
		show_msg("", 0, MessageType::Clean);
		return;
	}

	cur_set_hismith_speed = set_hismith_speed(0.0);
	QueryPerformanceCounter(&set_hismith_speed_time);
	prev_set_hismith_speed_time = set_hismith_speed_time;
	cur_time = set_hismith_speed_time;
	prev_time = cur_time;

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame, prev_frame;

	g_pCapture = new cv::VideoCapture;

	if (init_camera(*g_pCapture))
	{
		g_threaded_capture.start(g_pCapture);

		get_new_camera_frame(*g_pCapture, frame, msec_video_cur_pos);
		if (!get_hismith_pos_by_image(frame, cur_pos))
		{
			disconnect_from_hismith();
			g_threaded_capture.stop();
			g_high_precision_timer_guard.Stop();
			g_pCapture->release();
			delete g_pCapture;
			g_pCapture = NULL;
			return;
		}
		abs_cur_pos = get_abs_to_target_pos(cur_pos, 0);
	}
	else
	{
		delete g_pCapture;
		g_pCapture = NULL;
		error_msg("ERROR: Failed to connect to Webcam");
		return;
	}

	g_results_file_data += QString(
		"webcam_name:%1\n"
		"webcam_frame_width:%2\n"
		"webcam_frame_height:%3\n"
		"webcam_fps:%4\n"
		"webcam_focus:%5\n"
		"webcam_end_to_end_latency:%6\n")
		.arg(g_pW->ui->Webcams->itemText(g_pW->ui->Webcams->currentIndex()))
		.arg(g_webcam_frame_width)
		.arg(g_webcam_frame_height)
		.arg(g_webcam_fps)
		.arg(g_webcam_focus)
		.arg(g_webcam_end_to_end_latency);

	//-----------------------------------------------------
	// Connecting to video player with already opened video

	g_threaded_player_status.connect_to_player();
	g_video_player_status = g_threaded_player_status.make_video_player_status();
	get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
	g_actual_video_pos = cur_video_pos;
	prev_rate = g_video_player_status.rate;

	g_results_file_data += QString(
		"video_player_type:%1\n"
		"is_video_player_time_in_milliseconds:%2\n"
		"video_player_sys_time:%3\n")
		.arg(VideoPlayerTypesUtils::to_string(g_video_player_type))
		.arg(g_is_video_player_time_in_milliseconds)
		.arg(g_video_player_status.sys_time);

	//-----------------------------------------------------

	speeds_data all_speeds_data;
	if (!get_speed_statistics_data(all_speeds_data))
	{
		disconnect_from_hismith();
		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		g_pCapture->release();
		delete g_pCapture;
		g_pCapture = NULL;
		return;
	}

	if (g_speed_change_delay_from_settings_file == -1)
	{
		g_speed_change_delay = g_avg_time_delay;
	}

	g_results_file_data += QString("min_dt_between_speed_changes:%1\n"
		"device_speed_change_delay:%2\n")
		.arg(g_min_dt_between_speed_changes)
		.arg(g_speed_change_delay);
	g_results_file_data += QString("get_speed_statistics_data:\naverage_time_delay:%1\n").arg(g_avg_time_delay);
	for (int h_speed = 1; h_speed <= 100; h_speed++)
	{
		g_results_file_data += QString("h_speed:%1 total_average_speed:%2 time_delay:%3\n")
			.arg(h_speed)
			.arg(all_speeds_data.speed_data_vector[h_speed - 1].total_average_speed)
			.arg(all_speeds_data.speed_data_vector[h_speed - 1].time_delay);
	}
	g_results_file_data += QString("\n");

	struct time_statistic
	{
		int dt1;
		int dt2;
		int dt3;
		int dt4;
		int dt5;
		int dt6;
	};
	time_statistic time_stat;

	bool clear_msgs = true;

	_set_se_translator(trans_func);
	PVOID vehHandle = AddVectoredExceptionHandler(1, ExceptionTraceManager::VehHandler);

	if (g_initial_start)
	{
		g_initial_start = false;
		g_pause = true;
		clear_msgs = false;
		show_msg("", 0, MessageType::Clean);
		show_msg(QString("Pausing execution funscript at the begining\n%1").arg(get_add_msg_data()),
			5000, MessageType::Always, g_modify_funscript);
	}

	try
	{
		while (!g_stop_run)
		{
			g_runing_funscript_hismith = false;
			g_ccxlcx_lh_ratio = -1.0;

			if (clear_msgs)
			{
				if (!g_pause)
				{
					show_msg("", 0, MessageType::Clean);
				}
			}
			else
			{
				clear_msgs = true;
			}

			QueryPerformanceCounter(&cur_time);
			time_stat.dt6 = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
			time_stat.dt1 = -1;
			time_stat.dt2 = -1;
			time_stat.dt3 = -1;
			time_stat.dt4 = -1;
			time_stat.dt5 = -1;
			prev_time = cur_time;

			if (cur_set_hismith_speed != 0.0)
			{
				set_hismith_speed(0.0);
				prev_set_hismith_speed_time = set_hismith_speed_time;
				QueryPerformanceCounter(&set_hismith_speed_time);
			}

			if (g_pause && !g_update)
			{
				do
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
					g_actual_video_pos = cur_video_pos;
					if (prev_rate != g_video_player_status.rate)
					{
						prev_rate = g_video_player_status.rate;
						g_update = true;
					}
				} while (!g_stop_run && g_pause && !g_update);

				if (g_stop_run)
					break;
			}

			if (g_video_freezed)
			{
				do
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
					g_actual_video_pos = cur_video_pos;
				} while (g_video_freezed && !g_stop_run && !g_pause);
			}
			else
			{
				g_video_player_status = g_threaded_player_status.make_video_player_status();
				get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
				g_actual_video_pos = cur_video_pos;

				if (g_video_freezed)
				{
					do
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(100));
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos, false);
						g_actual_video_pos = cur_video_pos;
					} while (g_video_freezed && !g_stop_run && !g_pause);
				}
			}
			last_play_video_filepath = g_video_player_status.video_filepath;

			if (g_stop_run || (g_pause && !g_update))
			{
				continue;
			}

			if (last_load_funscript_video_filepath != last_play_video_filepath)
			{
				g_funscript_time_shift_ms = g_funscript_time_shift_ms_default;
				QFileInfo info(last_play_video_filepath);
				funscript_fname = QDir::toNativeSeparators(info.path() + "/" + info.completeBaseName() + ".funscript");

				if (!((funscript_fname.size() > 0) && QFile::exists(funscript_fname)))
				{
					if ((funscript_fname.size() > 0) && !QFile::exists(funscript_fname))
					{
						show_msg(QString("WARNING: Funscript not found (for current video): %1").arg(funscript_fname), 5000);
					}

					do
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(100));
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
					} while (last_play_video_filepath == g_video_player_status.video_filepath && !g_stop_run && !g_pause && !g_update);

					if (g_update)
					{
						g_update = false;
						clear_msgs = false;
						g_update_cvar.notify_all();
					}

					continue;
				}
			}

			QueryPerformanceCounter(&cur_time);
			time_stat.dt1 = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
			prev_time = cur_time;

			//-----------------------------------------------------
			// Load Funscript and Hismith statistical data
			std::vector<QPair<int, double>> funscript_data_maped;

			if ( (last_load_funscript_fname != funscript_fname) || g_was_change_in_use_modify_funscript_functions )
			{
				last_load_funscript_fname = funscript_fname;
				last_load_funscript_video_filepath = last_play_video_filepath;
				funscript_data_maped_full.clear();

				g_change_in_use_modify_funscript_functions_mutex.lock();
				bool get_data = get_parsed_funscript_data(funscript_fname, funscript_data_maped_full, all_speeds_data);
				g_was_change_in_use_modify_funscript_functions = false;
				g_change_in_use_modify_funscript_functions_mutex.unlock();

				if (!get_data)
				{
					do
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(100));
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
						g_actual_video_pos = cur_video_pos;
					} while (last_play_video_filepath == g_video_player_status.video_filepath && !g_stop_run && !g_pause && !g_update);

					if (g_update)
					{
						g_update = false;
						clear_msgs = false;
						g_update_cvar.notify_all();
					}

					continue;
				}
			}

			QueryPerformanceCounter(&cur_time);
			time_stat.dt2 = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
			prev_time = cur_time;

			bool found_start = false;
			double pos_offset;
			int search_video_pos;
			QString start_info;

			g_video_player_status = g_threaded_player_status.make_video_player_status();
			get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
			g_actual_video_pos = cur_video_pos;
			search_video_pos = cur_video_pos + g_funscript_time_shift_ms;
			prev_rate = g_video_player_status.rate;

			for (int i = 0; i < funscript_data_maped_full.size(); i++)
			{
				if (!found_start)
				{
					if (funscript_data_maped_full[i].first > search_video_pos)
					{
						found_start = true;

						if ((i > 0) && (funscript_data_maped_full[i].second != funscript_data_maped_full[i - 1].second))
						{
							search_start_pos = funscript_data_maped_full[i - 1].second + ((funscript_data_maped_full[i].second - funscript_data_maped_full[i - 1].second) * (search_video_pos - funscript_data_maped_full[i - 1].first)) / (funscript_data_maped_full[i].first - funscript_data_maped_full[i - 1].first);
							pos_offset = search_start_pos - fmod(search_start_pos, 360.0);
							search_start_pos = fmod(search_start_pos, 360.0);

							funscript_data_maped.push_back(QPair<int, double>(search_video_pos, search_start_pos));
							funscript_data_maped.push_back(QPair<int, double>(funscript_data_maped_full[i].first, funscript_data_maped_full[i].second - pos_offset));

							start_info += QString("search_video_time_and_exp_pos: [%1, %2] found_action_time_and_pos: [%3, %4] prev_action_time_and_pos: [%5, %6] pos_offset: %7")
								.arg(VideoTimeToStr(search_video_pos).c_str())
								.arg(search_start_pos)
								.arg(VideoTimeToStr(funscript_data_maped_full[i].first).c_str())
								.arg(funscript_data_maped_full[i].second - pos_offset)
								.arg(VideoTimeToStr(funscript_data_maped_full[i - 1].first).c_str())
								.arg(funscript_data_maped_full[i - 1].second - pos_offset)
								.arg(pos_offset);
						}
						else
						{
							search_start_pos = fmod(funscript_data_maped_full[i].second, 360.0);
							pos_offset = funscript_data_maped_full[i].second - search_start_pos;
							funscript_data_maped.push_back(QPair<int, double>(funscript_data_maped_full[i].first, search_start_pos));

							start_info += QString("search_video_time: %1 found_action_time_and_pos: [%2, %3] pos_offset: %4")
								.arg(VideoTimeToStr(search_video_pos).c_str())
								.arg(VideoTimeToStr(funscript_data_maped_full[i].first).c_str())
								.arg(search_start_pos)
								.arg(pos_offset);
						}
					}
				}
				else
				{
					funscript_data_maped.push_back(QPair<int, double>(funscript_data_maped_full[i].first, funscript_data_maped_full[i].second - pos_offset));
				}
			}

			if (funscript_data_maped.size() < 2)
			{
				show_msg(QString("There is not funscript data at this video pos in forward dirrection\nThe first action is at: %1").arg(VideoTimeToStr(funscript_data_maped_full[0].first).c_str()), 5000);
				do
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
					g_actual_video_pos = cur_video_pos;
					if (funscript_data_maped_full.size() > 0)
					{
						if (cur_video_pos < funscript_data_maped_full[funscript_data_maped_full.size() - 1].first)
						{
							break;
						}
					}

				} while ((last_play_video_filepath == g_video_player_status.video_filepath) && !g_stop_run && !g_pause && !g_update);

				if (g_update)
				{
					g_update = false;
					clear_msgs = false;
					g_update_cvar.notify_all();
				}

				continue;
			}
			else
			{
				if ((int)((double)(FS_FIRST(0) - search_video_pos) / g_video_player_status.rate) > 10000)
				{
					show_msg(QString("The first funscript video action will be afte %1 seconds at pos: %2").arg((int)((double)(FS_FIRST(0) - search_video_pos)/(g_video_player_status.rate*1000.0))).arg(VideoTimeToStr(FS_FIRST(0)).c_str()), 5000, MessageType::Always);
				}
			}

			{
				int last_i = 0;
				for (int i = 1; i < funscript_data_maped.size(); i++)
				{
					if ((funscript_data_maped[i].first - funscript_data_maped[i-1].first) < 10000)
					{
						last_i = i;
					}
					else
					{
						break;
					}
				}
				g_video_cur_actions_end_time = funscript_data_maped[last_i].first;
				g_video_cur_actions_start_pos = funscript_data_maped[0].second;

				get_new_camera_frame(*g_pCapture, frame, msec_video_cur_pos);
				get_res = get_hismith_pos_by_image(frame, cur_pos);
				if (!get_res)
				{
					show_msg(QString("Failed to get device position accoring webcam frame."));
					g_stop_run = true;
					continue;
				}
				abs_cur_pos = get_abs_to_target_pos(cur_pos, g_video_cur_actions_start_pos);
				g_d_from_search_start_pos = abs_cur_pos - g_video_cur_actions_start_pos;
			}

			if (g_stop_run || g_pause)
			{
				if (g_update)
				{
					std::lock_guard lk(g_update_mutex);
					show_msg("", 0, MessageType::Clean);
					show_msg(QString("Paused execution funscript.\n%1").arg(get_add_msg_data()), 5000, MessageType::Always, g_modify_funscript);
					g_update = false;
					clear_msgs = false;
					g_update_cvar.notify_all();
				}
				continue;
			}

			QueryPerformanceCounter(&cur_time);
			time_stat.dt3 = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
			prev_time = cur_time;

			int actions_size = funscript_data_maped.size();

			struct results_data
			{
				int avg_req_hismith_speed;
				int min_dt_between_speed_changes;
				int actual_action_id_dif;
				double move_dif;
				int dif_cur_vs_req_action_end_time;
				int dif_cur_vs_req_action_start_time;
				double dif_cur_vs_req_exp_pos = -999.0;
				int action_length_time;
				double req_dpos;
				double req_dpos_add;
				int req_speed;
				int start_speed;
				int end_speed;
				int hismith_speed_prev;
				int avg_hismith_speed_prev;
				int optimal_hismith_speed;
				int optimal_hismith_start_speed;
				QString action_start_video_time;
				QString hismith_speed_changed;
			};
			std::vector<results_data> results(actions_size);
			int results_size = 0;

			struct FrameData
			{
				double abs_pos;
				int video_pos;
			};

			uint64_t pool_size_bytes = min(static_cast<uint64_t>(g_webcam_fps *
				((double)(funscript_data_maped[actions_size - 1].first + 200 + std::abs(g_funscript_time_shift_ms) - cur_video_pos) / (g_video_player_status.rate * 1000.0)) *
				(double)sizeof(FrameData) * 1.2), 1ULL << 30); // no more than 1 Gbyte
			std::pmr::monotonic_buffer_resource mem_pool(pool_size_bytes);
			std::pmr::deque<FrameData> frames_data_history(&mem_pool);

			int dtime = 0;

			start_video_pos = cur_video_pos;
			QString start_video_name = g_video_player_status.video_filepath;
			//waiting for video unpaused

			bool position_was_aligned = false;
			bool video_was_paused = g_video_player_status.is_paused;

			if (g_is_video_player_time_in_milliseconds && g_video_player_status.is_paused)
			{
				get_new_camera_frame(*g_pCapture, frame, msec_video_cur_pos);
				get_res = get_hismith_pos_by_image(frame, cur_pos);
				if (!get_res)
				{
					show_msg(QString("Failed to get device position accoring webcam frame."));
					g_stop_run = true;
					break;
				}
				abs_cur_pos = get_abs_to_target_pos(cur_pos, funscript_data_maped[0].second);
				g_d_from_search_start_pos = abs_cur_pos - funscript_data_maped[0].second;

				if ((g_d_from_search_start_pos < g_min_search_pos_dif) || (g_d_from_search_start_pos > g_max_search_pos_dif))
				{
					dpos = funscript_data_maped[0].second - abs_cur_pos;
					if (dpos < 0) dpos += 360;
					dt = (int)((double)(FS_FIRST(0) - cur_video_pos) / g_video_player_status.rate) - g_speed_change_delay;

					int hspeed = g_hismith_speed_for_set_initial_pos;

					show_msg(QString("Align device position for run funscript actions..."), 5000, MessageType::Always);

					cur_set_hismith_speed = set_hismith_speed((double)hspeed / 100.0);
					prev_set_hismith_speed_time = set_hismith_speed_time;
					QueryPerformanceCounter(&set_hismith_speed_time);
					msec_video_prev_pos = -1;
					abs_prev_pos = 0;
					cur_speed = 0;
					double exp_abs_pos_before_speed_change_to_target_pos = 0.0;
					double abs_cur_pos_to_target_pos = 0.0;

					g_threaded_player_status.start(g_video_player_status, 100);

					do
					{
						// run in parallel
						{
							get_res = get_next_frame_and_cur_speed(*g_pCapture, frame,
								abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
								msec_video_prev_pos, abs_prev_pos);
							g_video_player_status = g_threaded_player_status.getLatestState();
							get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
							g_actual_video_pos = cur_video_pos;
						}

						if (!get_res)
						{
							show_msg("", 0, MessageType::Clean);
							show_msg(QString("Failed to get hismith position.\nPausing video if not and pausing hismith control."), 5000, MessageType::Always);
							g_pause = true;
							clear_msgs = false;
							break;
						}

						QueryPerformanceCounter(&cur_time);

						exp_abs_cur_pos = abs_cur_pos;
						if (cur_speed > 0)
						{
							__int64 webcam_time_diff = g_webcam_end_to_end_latency + max((cur_time.QuadPart * (__int64)1000) / Frequency.QuadPart - (g_delta_frame_read_time_vs_video_time + msec_video_cur_pos), 0);

							if (webcam_time_diff > 0)
							{
								int exp_abs_cur_dif = ((cur_speed * (double)(webcam_time_diff)) / 1000.0);
								exp_abs_cur_pos = abs_cur_pos + exp_abs_cur_dif;
							}
						}
						else if (time_diff_in_milliseconds(cur_time, set_hismith_speed_time, Frequency) >= 2000)
						{
							show_msg("", 0, MessageType::Clean);
							show_msg(QString("Failed to change hismith speed.\nPausing video if not and pausing hismith control."), 5000, MessageType::Always);
							g_pause = true;
							clear_msgs = false;
							break;
						}

						d_cur_from_search_start_pos = get_abs_to_target_pos(exp_abs_cur_pos, funscript_data_maped[0].second) - funscript_data_maped[0].second;
						d_exp_from_search_start_pos = get_abs_to_target_pos(exp_abs_cur_pos + ((cur_speed * (double)g_speed_change_delay) / 1000.0), funscript_data_maped[0].second) - funscript_data_maped[0].second;

						if (g_stop_run || g_pause || g_video_freezed || !g_video_player_status.is_paused || g_was_change_in_use_modify_funscript_functions || (last_play_video_filepath != g_video_player_status.video_filepath) || ((int)((double)(cur_video_pos - funscript_data_maped[1].first) / g_video_player_status.rate) > 200 + std::abs(g_funscript_time_shift_ms)) || (cur_video_pos < search_video_pos) || (prev_rate != g_video_player_status.rate))
						{
							break;
						}

					} while ( (d_cur_from_search_start_pos < g_min_search_pos_dif) ||
							(d_cur_from_search_start_pos > g_max_search_pos_dif) ||
							(d_exp_from_search_start_pos < g_min_search_pos_dif) ||
							(d_exp_from_search_start_pos > g_max_search_pos_dif) );

					g_threaded_player_status.stop();

					cur_set_hismith_speed = set_hismith_speed(0.0);
					prev_set_hismith_speed_time = set_hismith_speed_time;
					QueryPerformanceCounter(&set_hismith_speed_time);

					do
					{
						get_res = get_next_frame_and_cur_speed(*g_pCapture, frame,
							abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
							msec_video_prev_pos, abs_prev_pos);
					} while (cur_speed > 0);

					g_d_from_search_start_pos = get_abs_to_target_pos(abs_cur_pos, funscript_data_maped[0].second) - funscript_data_maped[0].second;

					if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || (last_play_video_filepath != g_video_player_status.video_filepath) || ((int)((double)(cur_video_pos - funscript_data_maped[1].first) / g_video_player_status.rate) > 200 + std::abs(g_funscript_time_shift_ms)) || (cur_video_pos < search_video_pos) || (prev_rate != g_video_player_status.rate))
					{
						if (g_pause)
						{
							g_video_player_status = g_threaded_player_status.make_video_player_status();
							if (!g_video_player_status.is_paused && (g_video_player_status.video_filepath.size() > 0))
							{
								g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
							}
							if (g_update)
							{
								show_cur_execution_status(QString("Paused execution funscript.\n"), 2000);
							}
						}

						continue;
					}

					if ((g_d_from_search_start_pos < g_min_search_pos_dif) || (g_d_from_search_start_pos > g_max_search_pos_dif))
					{
						position_was_aligned = true;
					}
				}
				else
				{
					position_was_aligned = true;
				}
			}

			g_video_player_status = g_threaded_player_status.make_video_player_status();
			get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
			g_actual_video_pos = cur_video_pos;
			start_time = cur_time;
			start_video_pos = cur_video_pos;

			if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || (last_play_video_filepath != g_video_player_status.video_filepath) || ((int)((double)(cur_video_pos - funscript_data_maped[1].first) / g_video_player_status.rate) > 200 + std::abs(g_funscript_time_shift_ms)) || (cur_video_pos < search_video_pos) || (prev_rate != g_video_player_status.rate) ||
				(g_is_video_player_time_in_milliseconds && !video_was_paused && g_video_player_status.is_paused))
			{
				if (g_pause)
				{
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					if (!g_video_player_status.is_paused && (g_video_player_status.video_filepath.size() > 0))
					{
						g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
					}
					if (g_update)
					{
						show_cur_execution_status(QString("Paused execution funscript.\n"), 2000);
					}
				}
				continue;
			}

			if (g_video_player_status.is_paused)
			{
				get_new_camera_frame(*g_pCapture, frame, msec_video_cur_pos);
				get_res = get_hismith_pos_by_image(frame, cur_pos);
				if (!get_res)
				{
					show_msg(QString("Failed to get device position accoring webcam frame."));
					g_stop_run = true;
					break;
				}
				abs_cur_pos = get_abs_to_target_pos(cur_pos, funscript_data_maped[0].second);
				g_d_from_search_start_pos = abs_cur_pos - funscript_data_maped[0].second;

				show_msg(QString("Ready to go!\n%1").arg(get_add_msg_data()), 5000, MessageType::Always, g_modify_funscript);
			}
			else
			{
				show_msg(QString("Runing!\n%1").arg(get_add_msg_data()), 2000, MessageType::Always, g_modify_funscript);
			}

			start_info += QString("\ncur_video_time:%1 before wait for video run").arg(VideoTimeToStr(cur_video_pos).c_str());

			QueryPerformanceCounter(&cur_time);
			time_stat.dt4 = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
			prev_time = cur_time;

			if (g_update)
			{
				std::lock_guard lk(g_update_mutex);
				g_update = false;
				g_update_cvar.notify_all();
			}

			while (
				g_video_player_status.is_paused ||
				( ((int)((double)(FS_FIRST(0) - cur_video_pos) / g_video_player_status.rate) > g_speed_change_delay + g_min_dt_between_speed_changes) && position_was_aligned ) ||
				((int)((double)(FS_FIRST(0) - cur_video_pos) / g_video_player_status.rate) >= g_speed_change_delay + 2*g_min_dt_between_speed_changes)
				)
				{
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
					g_actual_video_pos = cur_video_pos;
					start_time = cur_time;
					start_video_pos = cur_video_pos;

				if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || (last_play_video_filepath != g_video_player_status.video_filepath) || ((int)((double)(cur_video_pos - funscript_data_maped[1].first) / g_video_player_status.rate) > 200 + std::abs(g_funscript_time_shift_ms)) || (cur_video_pos < search_video_pos) || (prev_rate != g_video_player_status.rate) ||
					(g_video_player_status.is_paused && g_update) ||
					(g_video_player_status.is_paused && (cur_video_pos - search_video_pos >= 1000)) ||
					(g_is_video_player_time_in_milliseconds && !video_was_paused && g_video_player_status.is_paused))
				{
					break;
				}

				if (g_update)
				{
					show_cur_execution_status(QString("Ready to go!\n"));
				}
			}

			if ( (g_video_player_status.is_paused && g_update) ||
				(g_is_video_player_time_in_milliseconds && !video_was_paused && g_video_player_status.is_paused) )
			{
				continue;
			}

			g_runing_funscript_hismith = true;

			start_info += QString("\ncur_video_time:%1 after wait for video run").arg(VideoTimeToStr(cur_video_pos).c_str());

			int action_id = 1, action_id_start = 0;

			get_new_camera_frame(*g_pCapture, frame, msec_video_cur_pos);
			get_res = get_hismith_pos_by_image(frame, cur_pos);
			if (!get_res)
			{
				show_msg(QString("Failed to get device position accoring webcam frame."));
				g_stop_run = true;
				break;
			}
			abs_cur_pos = get_abs_to_target_pos(cur_pos, funscript_data_maped[action_id_start].second);
			start_info += QString("\nSetting abs_cur_pos to abs_cur_pos:%1 req_actio_start_pos:%2 cur_pos:%3 with action_id:%4")
				.arg(abs_cur_pos)
				.arg(funscript_data_maped[action_id - 1].second)
				.arg(cur_pos)
				.arg(action_id - 1);

			if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || (last_play_video_filepath != g_video_player_status.video_filepath) || ((int)((double)(cur_video_pos - funscript_data_maped[1].first) / g_video_player_status.rate) > 200 + std::abs(g_funscript_time_shift_ms)) || (cur_video_pos < search_video_pos) || (prev_rate != g_video_player_status.rate) ||
				(g_video_player_status.is_paused && (cur_video_pos - search_video_pos >= 1000)))
			{
				if (g_pause)
				{
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					if (!g_video_player_status.is_paused && (g_video_player_status.video_filepath.size() > 0))
					{
						g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
					}
					if (g_update)
					{
						show_cur_execution_status(QString("Paused execution funscript.\n"), 2000);
					}
				}

				g_results_file_data += QString("video_name:%1 start_t:%2[%3 msec] start_pos:%4 req_pos:%5\nvideo_speed_rate:%6\n%7\n\n")
					.arg(start_video_name)
					.arg(VideoTimeToStr(start_video_pos).c_str())
					.arg(start_video_pos)
					.arg(abs_cur_pos)
					.arg(funscript_data_maped[action_id - 1].second)
					.arg(g_video_player_status.rate)
					.arg(start_info);

				continue;
			}

			LARGE_INTEGER action_start_time, speed_change_time, prev_get_speed_time = start_time;
			double start_abs_pos, exp_abs_cur_pos_to_req_time, tmp_val, dif_cur_vs_req_action_start_time;
			int last_set_action_id_for_dif_cur_vs_req_exp_pos;

			double exp_abs_pos_before_speed_change, action_start_abs_pos;
			int req_speed, req_cur_speed, req_new_speed;
			double optimal_hismith_speed = 0, hismith_speed_prev = 0, optimal_hismith_start_speed = 0, avg_hismith_speed_prev = 0;
			QString actions_end_with = "success";
			bool speed_change_was_made = false;
			QString hismith_speed_changed;

			msec_video_prev_pos = -1;
			abs_prev_pos = 0;
			dpos = 0;
			cur_speed = 0;

			if (!g_is_video_player_time_in_milliseconds)
			{
				// for minimize time difference sync waiting for the nearest second change
				int prev_video_pos;
				do
				{
					prev_video_pos = cur_video_pos;
					g_video_player_status = g_threaded_player_status.make_video_player_status();
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
					g_actual_video_pos = cur_video_pos;
					start_time = cur_time;
					start_video_pos = cur_video_pos;
					if (g_update)
					{
						show_cur_execution_status(QString("Minimize time difference sync with video.\n"));
					}
				} while ((prev_video_pos / 1000 == cur_video_pos / 1000) && !g_stop_run && !g_pause);

				if (g_stop_run || g_pause)
				{
					break;
				}

				// updating abs_cur_pos due to time freeze (possible device position was changed during it)

				get_new_camera_frame(*g_pCapture, frame, msec_video_cur_pos);
				get_res = get_hismith_pos_by_image(frame, cur_pos);
				if (!get_res)
				{
					show_msg(QString("Failed to get device position accoring webcam frame."));
					g_stop_run = true;
					break;
				}
				abs_cur_pos = get_abs_to_target_pos(cur_pos, funscript_data_maped[action_id - 1].second);
				start_info += QString("\nUpdating abs_cur_pos after wait to abs_cur_pos:%1 req_actio_start_pos:%2 cur_pos:%3 with action_id:%4")
					.arg(abs_cur_pos)
					.arg(funscript_data_maped[action_id - 1].second)
					.arg(cur_pos)
					.arg(action_id - 1);
			}

			while ((action_id < actions_size) && ((int)((double)(FS_FIRST(action_id - 1) - cur_video_pos) / g_video_player_status.rate) < g_speed_change_delay))
			{
				start_info += QString("\ncur_video_time:%1 > (actio_start_time:%2 - device_speed_change_delay:%3) with action_id:%4 => action_id++")
					.arg(VideoTimeToStr(cur_video_pos).c_str())
					.arg(VideoTimeToStr(FS_FIRST(action_id - 1)).c_str())
					.arg(g_speed_change_delay)
					.arg(action_id);
				action_id++;
			}

			while ( (action_id < actions_size) &&
					( (double)(funscript_data_maped[action_id].second - abs_cur_pos) / (double)(FS_FIRST(action_id) - cur_video_pos)
					> 1.2 * ( ((double)(funscript_data_maped[action_id].second - funscript_data_maped[action_id_start].second)) /
				  			(double)(FS_FIRST(action_id) - FS_FIRST(action_id_start)) ) )
					)
			{
				start_info += QString("\nreq_speed/actions_speed:%1 > 1.2 with action_id:%4 => action_id++")
					.arg(((double)(funscript_data_maped[action_id].second - abs_cur_pos) / (double)(FS_FIRST(action_id) - cur_video_pos)) /
						((((double)(funscript_data_maped[action_id].second - funscript_data_maped[action_id_start].second)) / (double)(FS_FIRST(action_id) - FS_FIRST(action_id_start)))))
					.arg(action_id);
				action_id++;
			}

			int avg_req_speed, avg_req_hismith_speed, req_dt;

			avg_req_speed = (((double)(funscript_data_maped[action_id].second - abs_cur_pos) * 1000.0) /
				((double)(FS_FIRST(action_id) - cur_video_pos) / g_video_player_status.rate));
			avg_req_hismith_speed = get_avg_hismith_speed(all_speeds_data, avg_req_speed);
			req_dt = (g_min_dt_start_for_speed_40 * avg_req_hismith_speed) / 40;

			while (FS_FIRST(action_id) - cur_video_pos < req_dt)
			{
				start_info += QString("\n(action_id_end_time - cur_video_pos):%1 < req_dt:%2 (for avg_req_speed: %3) => action_id++")
					.arg(FS_FIRST(action_id) - cur_video_pos)
					.arg(req_dt)
					.arg(avg_req_hismith_speed);

				action_id++;
				avg_req_speed = (((double)(funscript_data_maped[action_id].second - abs_cur_pos) * 1000.0) /
					((double)(FS_FIRST(action_id) - cur_video_pos) / g_video_player_status.rate));
				avg_req_hismith_speed = get_avg_hismith_speed(all_speeds_data, avg_req_speed);
				req_dt = (g_min_dt_start_for_speed_40 * avg_req_hismith_speed) / 40;
			}

			start_abs_pos = abs_cur_pos;
			last_set_action_id_for_dif_cur_vs_req_exp_pos = action_id - 1;

			int prev_cur_video_pos = cur_video_pos;

			QueryPerformanceCounter(&cur_time);
			time_stat.dt5 = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
			prev_time = cur_time;
			// required for check computer freezes
			prev_get_speed_time = cur_time;

			start_info += QString("\n\nInitial target action_id:%1 action_id_start:%2\n"
				"dstart_pos_cur_vs_act_id_0:%3 dstart_time_cur_vs_act_id_0:%4\n"
				"dstart_pos_cur_vs_act_id_start:%5 dstart_time_cur_vs_act_id_start:%6\n"
				"req_speed/actions_speed:%7\n")
				.arg(action_id)
				.arg(action_id_start)
				.arg(abs_cur_pos - funscript_data_maped[0].second)
				.arg((start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)) - FS_FIRST(0))
				.arg(abs_cur_pos - funscript_data_maped[action_id_start].second)
				.arg((start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)) - FS_FIRST(action_id_start))
				.arg(( (double)(funscript_data_maped[action_id].second - abs_cur_pos) / (double)(FS_FIRST(action_id) - cur_video_pos) ) /
						( (((double)(funscript_data_maped[action_id].second - funscript_data_maped[action_id_start].second)) / (double)(FS_FIRST(action_id) - FS_FIRST(action_id_start))) ));

			const __int64 start_time_in_ms = (start_time.QuadPart * (__int64)1000) / Frequency.QuadPart;

			{
				__int64 frame_time_in_ms = g_delta_frame_read_time_vs_video_time + msec_video_cur_pos - g_webcam_end_to_end_latency;
				int frame_video_pos = start_video_pos + (int)((double)(frame_time_in_ms - start_time_in_ms) * g_video_player_status.rate);
				frames_data_history.push_back({ abs_cur_pos, frame_video_pos });
			}

			g_threaded_player_status.start(g_video_player_status, 250);

			while (action_id < actions_size)
			{
				speed_change_was_made = false;
				QueryPerformanceCounter(&cur_time);
				action_start_time = cur_time;

				exp_abs_cur_pos = abs_cur_pos;
				if (cur_speed > 0)
				{
					__int64 webcam_time_diff = g_webcam_end_to_end_latency + max((cur_time.QuadPart * (__int64)1000) / Frequency.QuadPart - (g_delta_frame_read_time_vs_video_time + msec_video_cur_pos), 0);

					if (webcam_time_diff > 0)
					{
						int exp_abs_cur_dif = ((cur_speed * (double)(webcam_time_diff)) / 1000.0);
						exp_abs_cur_pos = abs_cur_pos + exp_abs_cur_dif;
						hismith_speed_changed += QString("\n\t[exp_abs_cur_dif:%1 webcam_time_diff:%2 cur_speed:%3]")
							.arg(exp_abs_cur_dif)
							.arg(webcam_time_diff)
							.arg(cur_speed);
					}
				}

				hismith_speed_changed.clear();

				if (g_update && !g_pause)
				{
					show_cur_execution_status(QString("Runing!\n"), 2000);
				}

				int actual_action_id = action_id;
				g_actual_video_pos = start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate);
				while (actual_action_id > 1 && (FS_FIRST(actual_action_id - 1) > g_actual_video_pos))
				{
					actual_action_id--;
				}

				double dpos_exp = 0.0;
				if ( (g_actual_video_pos > FS_FIRST(actual_action_id - 1)) &&
						(g_actual_video_pos <= FS_FIRST(actual_action_id)) )
				{
					dpos_exp = ((funscript_data_maped[actual_action_id].second - funscript_data_maped[actual_action_id - 1].second) *
						(g_actual_video_pos - FS_FIRST(actual_action_id - 1))) /
						(FS_FIRST(actual_action_id) - FS_FIRST(actual_action_id - 1));
				}
				double req_dpos = funscript_data_maped[action_id].second - funscript_data_maped[actual_action_id - 1].second - dpos_exp;
				double cur_dpos = funscript_data_maped[action_id].second - exp_abs_cur_pos;

				double move_dif = cur_dpos - req_dpos;

				if (move_dif >= 360)
				{
					move_dif = move_dif - fmod(move_dif, 360.0);
					hismith_speed_changed += QString("\n\t[skip_part_of_moves_by_shift_abs_cur_pos_on:%1]").arg(move_dif);
					abs_cur_pos += move_dif;
					exp_abs_cur_pos += move_dif;
					shift_get_next_frame_and_cur_speed_data(move_dif);
				}

				// in case if user manually changed speed higher than it should be or for some other reasons
				if (move_dif < -360)
				{
					move_dif = -move_dif;
					move_dif = move_dif - fmod(move_dif, 360.0);
					move_dif = -move_dif;
					hismith_speed_changed += QString("\n\t[it_looks_user_manually_changed_speed][shift_abs_cur_pos_on:%1]").arg(move_dif);
					abs_cur_pos += move_dif;
					exp_abs_cur_pos += move_dif;
					shift_get_next_frame_and_cur_speed_data(move_dif);
				}

				int min_dt_between_speed_changes = g_min_dt_between_speed_changes;

				int fut_action_id = action_id;

				while ( fut_action_id < actions_size - 1 &&
						(((double)(FS_FIRST(fut_action_id) - FS_FIRST(action_id - 1)) / g_video_player_status.rate) < min_dt_between_speed_changes) )
				{
					fut_action_id++;
				}

				int target_action_end_video_time = FS_FIRST(action_id);
				double target_action_end_pos = funscript_data_maped[action_id].second;

				if (fut_action_id > action_id)
				{
					target_action_end_video_time = FS_FIRST(action_id - 1) + (int)((double)min_dt_between_speed_changes * g_video_player_status.rate);

					dpos_exp = ((funscript_data_maped[fut_action_id].second - funscript_data_maped[fut_action_id - 1].second) *
						(target_action_end_video_time - FS_FIRST(fut_action_id - 1))) /
						(FS_FIRST(fut_action_id) - FS_FIRST(fut_action_id - 1));

					target_action_end_pos = funscript_data_maped[fut_action_id - 1].second + dpos_exp;
				}

				avg_req_speed = ( ((double)(funscript_data_maped[fut_action_id].second - funscript_data_maped[actual_action_id - 1].second) * 1000.0) /
										((double)(FS_FIRST(fut_action_id) - FS_FIRST(actual_action_id - 1)) / g_video_player_status.rate) );

				avg_req_hismith_speed = get_avg_hismith_speed(all_speeds_data, avg_req_speed);

				action_start_abs_pos = exp_abs_cur_pos;
				action_start_speed = cur_speed;
				speed_change_time.QuadPart = -1;

				dif_cur_vs_req_action_start_time = (start_video_pos + (int)((double)(time_diff_in_milliseconds(action_start_time, start_time, Frequency)) * g_video_player_status.rate)) - FS_FIRST(action_id - 1);

				dt = ((double)(target_action_end_video_time - (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate))) / g_video_player_status.rate);
				if (dt < g_speed_change_delay + min_dt_between_speed_changes)
				{
					hismith_speed_changed += QString("\n\t[action_id++: dt:(%1) < req:(%2)]").arg(dt).arg(g_speed_change_delay + min_dt_between_speed_changes);

					results[action_id - 1].avg_req_hismith_speed = avg_req_hismith_speed;
					results[action_id - 1].min_dt_between_speed_changes = min_dt_between_speed_changes;
					results[action_id - 1].actual_action_id_dif = actual_action_id - action_id;
					results[action_id - 1].move_dif = move_dif;
					results[action_id - 1].action_start_video_time = VideoTimeToStr(FS_FIRST(action_id - 1)).c_str();
					results[action_id - 1].dif_cur_vs_req_action_end_time = (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)) - FS_FIRST(action_id);
					results[action_id - 1].dif_cur_vs_req_action_start_time = dif_cur_vs_req_action_start_time;
					results[action_id - 1].action_length_time = FS_FIRST(action_id) - FS_FIRST(action_id - 1);
					results[action_id - 1].req_dpos = funscript_data_maped[action_id].second - funscript_data_maped[action_id - 1].second;
					results[action_id - 1].req_dpos_add = funscript_data_maped[action_id - 1].second - action_start_abs_pos;
					results[action_id - 1].start_speed = (int)action_start_speed;
					results[action_id - 1].end_speed = (int)cur_speed;
					results[action_id - 1].hismith_speed_changed = hismith_speed_changed;
					action_id++;
					continue;
				}

				hismith_speed_prev = cur_set_hismith_speed;
				avg_hismith_speed_prev = (double)get_avg_hismith_speed(all_speeds_data, action_start_speed) / 100.0;
				exp_abs_pos_before_speed_change = exp_abs_cur_pos + ((cur_speed * min((double)g_speed_change_delay, dt)) / 1000.0);
				dpos = target_action_end_pos - exp_abs_cur_pos;
				req_speed = (dpos * 1000) / (int)dt;

				optimal_hismith_speed = (double)get_optimal_hismith_speed(all_speeds_data, (int)(hismith_speed_prev * 100.0), cur_speed, dpos, dt) / 100.0;
				optimal_hismith_start_speed = optimal_hismith_speed;

				if (
					((optimal_hismith_start_speed != cur_set_hismith_speed) && ((int)(time_diff_in_milliseconds(cur_time, set_hismith_speed_time, Frequency)) >= min_dt_between_speed_changes)) ||
					((cur_set_hismith_speed == 0) && ((int)(time_diff_in_milliseconds(cur_time, set_hismith_speed_time, Frequency)) > 3*min_dt_between_speed_changes))
					)
				{
					if ((cur_set_hismith_speed == 0) && (optimal_hismith_start_speed == cur_set_hismith_speed))
					{
						hismith_speed_changed += QString("\n\t[optimal_hismith_start_speed == cur_set_hismith_speed == 0 forcing_to_stop_device: dt:%1]").arg((int)(time_diff_in_milliseconds(cur_time, set_hismith_speed_time, Frequency)));
					}

					optimal_hismith_start_speed = set_hismith_speed(optimal_hismith_start_speed);
					cur_set_hismith_speed = optimal_hismith_start_speed;
					prev_set_hismith_speed_time = set_hismith_speed_time;
					QueryPerformanceCounter(&set_hismith_speed_time);
					speed_change_was_made = true;

					hismith_speed_changed += QString("\n\t[act_start spd_change: new_set_h_spd:%1 opt_h_spd:%2 set_h_spd_dt:%3 tm_ofs_to_end:%4 cur_spd:%5 req_spd:%6 req_pos_vs_cur:%7]")
						.arg((int)(cur_set_hismith_speed * 100.0))
						.arg((int)(optimal_hismith_speed * 100.0))
						.arg((int)(time_diff_in_milliseconds(set_hismith_speed_time, prev_set_hismith_speed_time, Frequency)))
						.arg(FS_FIRST(action_id) - (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)))
						.arg(cur_speed)
						.arg(req_speed)
						.arg(funscript_data_maped[action_id].second - exp_abs_cur_pos);
				}

				do
				{
					if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || g_video_player_status.is_paused ||
						((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) > (g_is_video_player_time_in_milliseconds ? 300 : 1000)) ||
						((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) < -300) ||
						(last_play_video_filepath != g_video_player_status.video_filepath) || (prev_rate != g_video_player_status.rate))
					{
						break;
					}

					get_res = get_next_frame_and_cur_speed(*g_pCapture, frame,
						abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
						msec_video_prev_pos, abs_prev_pos);

					if (!get_res)
					{
						show_msg("", 0, MessageType::Clean);
						show_msg(QString("Failed to get hismith position.\nPausing video if not and pausing hismith control."));
						g_pause = true;
						clear_msgs = false;
						break;
					}

					QueryPerformanceCounter(&cur_time);

					{
						__int64 frame_time_in_ms = g_delta_frame_read_time_vs_video_time + msec_video_cur_pos - g_webcam_end_to_end_latency;
						int frame_video_pos = start_video_pos + (int)((double)(frame_time_in_ms - start_time_in_ms) * g_video_player_status.rate);
						frames_data_history.push_back({ abs_cur_pos, frame_video_pos });
					}

					exp_abs_cur_pos = abs_cur_pos;
					if (cur_speed > 0)
					{
						__int64 webcam_time_diff = g_webcam_end_to_end_latency + max((cur_time.QuadPart * (__int64)1000) / Frequency.QuadPart - (g_delta_frame_read_time_vs_video_time + msec_video_cur_pos), 0);

						if (webcam_time_diff > 0)
						{
							int exp_abs_cur_dif = ((cur_speed * (double)(webcam_time_diff)) / 1000.0);
							exp_abs_cur_pos = abs_cur_pos + exp_abs_cur_dif;
							hismith_speed_changed += QString("\n\t[exp_abs_cur_dif:%1 webcam_time_diff:%2 cur_speed:%3]")
								.arg(exp_abs_cur_dif)
								.arg(webcam_time_diff)
								.arg(cur_speed);
						}
					}

					if ((int)(time_diff_in_milliseconds(cur_time, prev_get_speed_time, Frequency)) > g_cpu_freezes_timeout)
					{
						break;
					}

					prev_vp_st_poll_time = g_video_player_status.poll_time;
					g_video_player_status = g_threaded_player_status.getLatestState();
					prev_cur_video_pos = cur_video_pos;
					get_cur_video_pos(g_video_player_status, cur_time, cur_video_pos);
					g_actual_video_pos = cur_video_pos;

					if (g_video_player_status.poll_time.QuadPart != prev_vp_st_poll_time.QuadPart)
					{
						update_start_video_pos(start_video_pos, cur_video_pos, cur_time, start_time, Frequency, hismith_speed_changed);

						if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || g_video_player_status.is_paused ||
							((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) > (g_is_video_player_time_in_milliseconds ? 300 : 1000)) ||
							((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) < -300) ||
							(last_play_video_filepath != g_video_player_status.video_filepath) || (prev_rate != g_video_player_status.rate))
						{
							break;
						}
					}

					if (g_update && !g_pause)
					{
						show_cur_execution_status(QString("Runing!\n"), 2000);
					}

					{
						prev_get_speed_time = cur_time;
						prev_cur_speed = cur_speed;
					}

					dt = (double)(target_action_end_video_time - (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate))) / g_video_player_status.rate;
					dpos = target_action_end_pos - exp_abs_cur_pos;
					exp_abs_pos_before_speed_change = exp_abs_cur_pos + ((cur_speed * min((double)g_speed_change_delay, dt)) / 1000.0);

					if ( ((int)(time_diff_in_milliseconds(cur_time, set_hismith_speed_time, Frequency)) >= min_dt_between_speed_changes) &&
							(dt >= g_speed_change_delay + min_dt_between_speed_changes) )
					{
						req_cur_speed = max((dpos * 1000) / (int)dt, 0);

						optimal_hismith_speed = (double)get_optimal_hismith_speed(all_speeds_data, (int)(cur_set_hismith_speed * 100.0), cur_speed, dpos, dt) / 100.0;

						if (cur_set_hismith_speed != optimal_hismith_speed)
						{
							cur_set_hismith_speed = set_hismith_speed(optimal_hismith_speed);
							prev_set_hismith_speed_time = set_hismith_speed_time;
							QueryPerformanceCounter(&set_hismith_speed_time);

							if (!speed_change_was_made)
							{
								speed_change_was_made = true;
								hismith_speed_changed += QString("\n\t[spd_change: new_set_h_spd:%1 opt_h_spd:%2 set_h_spd_dt:%3 tm_ofs_to_end:%4 cur_spd:%5 req_cur_spd:%6 req_pos_vs_cur:%7]")
									.arg((int)(cur_set_hismith_speed * 100.0))
									.arg((int)(optimal_hismith_speed * 100.0))
									.arg((int)(time_diff_in_milliseconds(set_hismith_speed_time, prev_set_hismith_speed_time, Frequency)))
									.arg(FS_FIRST(action_id) - (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)))
									.arg(cur_speed)
									.arg(req_cur_speed)
									.arg(funscript_data_maped[action_id].second - exp_abs_cur_pos);
							}
							else
							{
								hismith_speed_changed += QString("\n\t[add spd_change: new_set_h_spd:%1 opt_h_spd:%2 set_h_spd_dt:%3 tm_ofs_to_end:%4 cur_spd:%5 req_cur_spd:%6 req_pos_vs_cur:%7]")
									.arg((int)(cur_set_hismith_speed * 100.0))
									.arg((int)(optimal_hismith_speed * 100.0))
									.arg((int)(time_diff_in_milliseconds(set_hismith_speed_time, prev_set_hismith_speed_time, Frequency)))
									.arg(FS_FIRST(action_id) - (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)))
									.arg(cur_speed)
									.arg(req_cur_speed)
									.arg(funscript_data_maped[action_id].second - exp_abs_cur_pos);
							}
						}
					}

					dt = (double)(FS_FIRST(action_id) - (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate))) / g_video_player_status.rate;
					dtime = (action_id < actions_size - 1) ? g_speed_change_delay : 0;

				} while (dt > dtime);

				results[action_id - 1].avg_req_hismith_speed = avg_req_hismith_speed;
				results[action_id - 1].min_dt_between_speed_changes = min_dt_between_speed_changes;
				results[action_id - 1].actual_action_id_dif = actual_action_id - action_id;
				results[action_id - 1].move_dif = move_dif;
				results[action_id - 1].action_start_video_time = VideoTimeToStr(FS_FIRST(action_id - 1)).c_str();
				results[action_id - 1].dif_cur_vs_req_action_end_time = (start_video_pos + (int)((double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) * g_video_player_status.rate)) - FS_FIRST(action_id);
				results[action_id - 1].dif_cur_vs_req_action_start_time = dif_cur_vs_req_action_start_time;
				results[action_id - 1].action_length_time = FS_FIRST(action_id) - FS_FIRST(action_id - 1);
				results[action_id - 1].req_dpos = funscript_data_maped[action_id].second - funscript_data_maped[action_id - 1].second;
				results[action_id - 1].req_dpos_add = funscript_data_maped[action_id - 1].second - action_start_abs_pos;
				results[action_id - 1].req_speed = req_speed;
				results[action_id - 1].start_speed = (int)action_start_speed;
				results[action_id - 1].end_speed = (int)cur_speed;
				results[action_id - 1].hismith_speed_prev = (int)(hismith_speed_prev * 100.0);
				results[action_id - 1].avg_hismith_speed_prev = (int)(avg_hismith_speed_prev * 100.0);
				results[action_id - 1].optimal_hismith_speed = (int)(optimal_hismith_speed * 100.0);
				results[action_id - 1].optimal_hismith_start_speed = (int)(optimal_hismith_start_speed * 100.0);
				results[action_id - 1].hismith_speed_changed = hismith_speed_changed;

				if ((int)(time_diff_in_milliseconds(cur_time, prev_get_speed_time, Frequency)) > g_cpu_freezes_timeout)
				{
					actions_end_with = QString("It looks you get CPU freezes now, restarting all actions.");
					show_msg(actions_end_with);
					actions_size = action_id;
					break;
				}

				if (g_stop_run || g_pause || g_video_freezed || g_was_change_in_use_modify_funscript_functions || g_video_player_status.is_paused ||
					((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) > (g_is_video_player_time_in_milliseconds ? 300 : 1000)) ||
					((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) < -300) ||
					(last_play_video_filepath != g_video_player_status.video_filepath) || (prev_rate != g_video_player_status.rate))
				{
					if (last_play_video_filepath != g_video_player_status.video_filepath)
					{
						show_msg("Played video was changed");
						actions_end_with = QString("Played video was changed: last_play_video_filepath (%1) != video_filepath (%2)").arg(last_play_video_filepath).arg(g_video_player_status.video_filepath);
					}
					else if ((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) > (g_is_video_player_time_in_milliseconds ? 300 : 1000))
					{
						show_msg("Video time was jumped forward");
						actions_end_with = QString("Video time was jumped forward: cur_video_pos - prev_cur_video_pos == %1").arg(cur_video_pos - prev_cur_video_pos);
					}
					else if ((int)((double)(cur_video_pos - prev_cur_video_pos) / g_video_player_status.rate) < -300)
					{
						show_msg("Video time was jumped backward");
						actions_end_with = QString("Video time was jumped backward: cur_video_pos - prev_cur_video_pos == %1").arg(cur_video_pos - prev_cur_video_pos);
					}
					else if (prev_rate != g_video_player_status.rate)
					{
						show_msg(QString("Video speed rate was changed to: %1").arg(g_video_player_status.rate));
						actions_end_with = QString("Video speed rate was changed: prev_rate: %1 != g_video_player_status.rate: %2")
							.arg(prev_rate)
							.arg(g_video_player_status.rate);
					}
					else if (g_pause)
					{

						actions_end_with = QString("g_pause");
						g_threaded_player_status.stop();
						g_video_player_status = g_threaded_player_status.make_video_player_status();
						if (!g_video_player_status.is_paused && (g_video_player_status.video_filepath.size() > 0))
						{
							g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
						}
						if (g_update)
						{
							show_cur_execution_status(QString("Paused execution funscript.\n"), 2000);
						}
					}
					else if (g_stop_run)
					{
						actions_end_with = QString("g_stop_run");
					}
					else if (g_video_freezed)
					{
						actions_end_with = QString("g_video_freezed");
					}
					else if (g_was_change_in_use_modify_funscript_functions)
					{
						actions_end_with = QString("g_was_change_in_use_modify_funscript_functions");
					}
					else if (g_video_player_status.is_paused)
					{
						actions_end_with = QString("video_is_paused");
					}
					else
					{
						actions_end_with = QString("unknown reason");
					}

					actions_size = action_id;
					break;
				}

				action_id++;
			}

			g_threaded_player_status.stop();

			QueryPerformanceCounter(&cur_time);
			prev_time = cur_time;
			int avg_dif_cur_vs_req_exp_pos = -999;
			int deviation_dif_cur_vs_req_exp_pos = -999;

			if (actions_size > 2)
			{
				int i = 0;
				int _id = 1;
				__int64 cnt = 0;
				__int64 sum_dif_cur_vs_req_exp_pos = 0;
				__int64 sum_sq_dif_cur_vs_req_exp_pos = 0;
				FrameData frame_data_prev;

				for (const FrameData& frame_data : frames_data_history)
				{
					if (i == 0)
					{
						frame_data_prev = frame_data;
					}

					if (frame_data.video_pos >= FS_FIRST(_id))
					{
						if (frame_data_prev.video_pos <= FS_FIRST(_id))
						{
							double exp_abs_cur_pos_to_req_time =
								(double)frame_data_prev.abs_pos +
								(((double)(FS_FIRST(_id) - frame_data_prev.video_pos) /
								(double)(frame_data.video_pos - frame_data_prev.video_pos)) *
								(double)(frame_data.abs_pos - frame_data_prev.abs_pos));
							results[_id - 1].dif_cur_vs_req_exp_pos = exp_abs_cur_pos_to_req_time - funscript_data_maped[_id].second;
							sum_dif_cur_vs_req_exp_pos += results[_id - 1].dif_cur_vs_req_exp_pos;
							sum_sq_dif_cur_vs_req_exp_pos += results[_id - 1].dif_cur_vs_req_exp_pos * results[_id - 1].dif_cur_vs_req_exp_pos;
							cnt++;
						}

						_id++;

						if (_id > actions_size - 1)
						{
							break;
						}
					}

					frame_data_prev = frame_data;
					i++;
				}

				if (cnt > 0)
				{
					avg_dif_cur_vs_req_exp_pos = sum_dif_cur_vs_req_exp_pos / cnt;
					deviation_dif_cur_vs_req_exp_pos = std::sqrt(sum_sq_dif_cur_vs_req_exp_pos / cnt);
				}
			}

			QString result_str = start_info + QString("\n");
			for (int i = 0; i < actions_size; i++)
			{
				result_str += QString("dif_end_pos:%1 start_t:%2 len:%3 req_dpos:%4+(%5) dif_start_t:%6 dif_end_t:%7 "
									"actual_action_id_dif:%8 move_dif:%9 avg_req_hismith_speed:%10 min_dt_between_speed_changes:%11 "
									"start_spd:%12 end_spd:%13 req_avg_speed:%14 prev_set_end_h_spd:%15 prev_real_end_h_spd:%16 "
									"opt_avg_h_spd:%17 set_start_h_spd:%18 add_info:%19\n")
					.arg(results[i].dif_cur_vs_req_exp_pos != -999 ? QString::number(results[i].dif_cur_vs_req_exp_pos) : "unknown")
					.arg(results[i].action_start_video_time)
					.arg(results[i].action_length_time)
					.arg(results[i].req_dpos)
					.arg(results[i].req_dpos_add)
					.arg(results[i].dif_cur_vs_req_action_start_time)
					.arg(results[i].dif_cur_vs_req_action_end_time)
					.arg(results[i].actual_action_id_dif)
					.arg(results[i].move_dif)
					.arg(results[i].avg_req_hismith_speed)
					.arg(results[i].min_dt_between_speed_changes)
					.arg(results[i].start_speed)
					.arg(results[i].end_speed)
					.arg(results[i].req_speed)
					.arg(results[i].hismith_speed_prev)
					.arg(results[i].avg_hismith_speed_prev)
					.arg(results[i].optimal_hismith_speed)
					.arg(results[i].optimal_hismith_start_speed)
					.arg(results[i].hismith_speed_changed);
			}
			result_str += QString(
				"actions_end_with: %1\n"
				"average_dif_end_pos: %2 deviation_dif_end_pos: %3\n"
				"\n")
				.arg(actions_end_with)
				.arg(avg_dif_cur_vs_req_exp_pos != -999 ? QString::number(avg_dif_cur_vs_req_exp_pos) : "unknown")
				.arg(deviation_dif_cur_vs_req_exp_pos != -999 ? QString::number(deviation_dif_cur_vs_req_exp_pos) : "unknown");

			g_results_file_data += QString(	"time_statistic: dt1:%1 dt2:%2 dt3:%3 dt4:%4 dt5:%5 dt6:%6\n"
							"video_name:%7 start_t:%8[%9 msec] start_pos:%10 req_pos:%11\n"
							"video_speed_rate:%12\n"
							"%13")
				.arg(time_stat.dt1)
				.arg(time_stat.dt2)
				.arg(time_stat.dt3)
				.arg(time_stat.dt4)
				.arg(time_stat.dt5)
				.arg(time_stat.dt6)
				.arg(start_video_name)
				.arg(VideoTimeToStr(start_video_pos).c_str())
				.arg(start_video_pos)
				.arg(start_abs_pos)
				.arg(funscript_data_maped[0].second)
				.arg(g_video_player_status.rate)
				.arg(result_str);

			cur_set_hismith_speed = set_hismith_speed(0.0);
			prev_set_hismith_speed_time = set_hismith_speed_time;
			QueryPerformanceCounter(&set_hismith_speed_time);

			if (p_save_results)
			{
				p_save_results->join();
				delete p_save_results;
				p_save_results = NULL;
			}

			p_save_results = new std::thread([results_file_path = g_results_file_path, results_file_data = g_results_file_data] {
				save_results_file_data(results_file_path, results_file_data);
			} );

			g_results_file_data.clear();
		}
	}
	catch (const HardwareException& e) {
		error_msg(QString("Caught %1").arg(e.toQString()));
	}
	catch (const std::exception& e) {
		// Get the stack trace saved from VEH for the current thread
		QString trace = QString::fromStdString(ExceptionTraceManager::last_cpp_trace);

		error_msg(QString("Caught C++ Exception: %1\nStack Trace:\n%2")
			.arg(e.what())
			.arg(trace));
	}
	catch (...) {
		error_msg(QString("Caught Unknown Exception"));
	}

	RemoveVectoredExceptionHandler(vehHandle);

	if (p_save_results)
	{
		p_save_results->join();
		delete p_save_results;
		p_save_results = NULL;
	}

	if (g_results_file_data.length() > 0)
	{
		save_results_file_data(g_results_file_path, g_results_file_data);
	}

	if (g_update)
	{
		std::lock_guard lk(g_update_mutex);
		g_update = false;
		g_update_cvar.notify_all();
	}

	disconnect_from_hismith();

	g_threaded_capture.stop();
	g_high_precision_timer_guard.Stop();
	g_pCapture->release();
	delete g_pCapture;
	g_pCapture = NULL;

	g_threaded_player_status.stop();
	g_video_player_status = g_threaded_player_status.make_video_player_status();
	if ((g_video_player_status.video_filepath.size() != 0) && (!g_video_player_status.is_paused))
	{
		g_video_player_status = g_threaded_player_status.make_video_player_status(VideoPlayerCommand::Pause);
	}

	g_threaded_player_status.disconnect_from_player();
}

void disconnect_from_hismith()
{
	//-----------------------------------------------------
	//  Direct BLE (WinRT)
	//
	//  1. Send "speed = 0" to stop the motor.
	//  2. Wait ~1 second for mechanical inertia to settle (500ms per the
	//     project spec, +500ms safety margin).
	//  3. Release the BLE GATT link (Windows close + COM-ref drop) so that
	//     the radio is immediately available for Intiface Central.
	// The WinRtBleManager is SHARED between the Hismith and the F21S
	// (FredorchF21S) protocols. Only handle the link here when it actually
	// belongs to a Hismith device: when the F21S is connected, sending
	// Hismith speed frames is dropped ("protocol mode unresolved") and the
	// teardown below would close the link before
	// FredorchF21sController::disconnect() can deliver its stop frames.
	if (g_pW && g_pW->m_bleManager && g_pW->m_bleManager->isConnected()
		&& (g_pW->m_bleManager->getProtocolMode() == DeviceProtocolMode::LegacyHismith
			|| g_pW->m_bleManager->getProtocolMode() == DeviceProtocolMode::HismithMini))
	{
		g_pW->m_bleManager->sendSpeedCommand(0);
		// Wait ~1s for the motor to mechanically settle.  event_pump_pause
		// pumps the Qt message loop so the WinRT `Completed` delegate of the
		// speed=0 write fires on this STA thread BEFORE disconnectDevice() runs
		// its drain loop. (A bare sleep_for would leave inFlightWrites > 0 and
		// disconnectDevice() would report `N writes still in flight after 500ms
		// drain -- abandoning` -- exactly the log line we are fixing.)
		// event_pump_pause(1000);
		std::this_thread::sleep_for(std::chrono::milliseconds(1000));
		g_pW->m_bleManager->disconnectDevice();
		return;
	}

	//-----------------------------------------------------
	//  Intiface Central / Buttplug.io
	if (g_pClient && g_pMyDevice)
	{
		g_pClient->stopAllDevices();
		g_myDevices.clear();
		delete g_pClient;
		g_pClient = NULL;
		g_pMyDevice = NULL;
	}
}

bool get_devices_list(bool show_msgs)
{
	bool res = false;
	//-----------------------------------------------------
	// Connecting to Hismith
	// NOTE: At first start: intiface central

	if (!g_pClient)
	{
		g_pClient = new Client(g_intiface_central_client_url, g_intiface_central_client_port);
		g_pClient->connect(callbackFunction);
	}

	_tmp_got_client_msg = false;
	g_pClient->requestDeviceList();
	g_pClient->startScan();
	while (1) {
		std::this_thread::sleep_for(std::chrono::milliseconds(2000));
		g_pClient->stopScan();
		break;
	}

	g_myDevices = g_pClient->getDevices();

	if (show_msgs && (g_myDevices.size() == 0))
	{
		if (!_tmp_got_client_msg)
		{
			warning_msg(QString("It looks \"Intiface Central\" not started\nor has another client URL: %1 or port: %2\nPlease start and \"Refresh Devices List\"").arg(g_intiface_central_client_url.c_str()).arg(g_intiface_central_client_port), "Getting Devices List");
		}
		else
		{
			warning_msg("It Looks no any device connected to \"Intiface Central\".\nPlease connect and \"Refresh Devices List\"", "Getting Devices List");
		}
	}
	else
	{
		res = true;
	}

	return res;
}

bool connect_to_hismith()
{
	bool res = false;

	disconnect_from_hismith();

	//-----------------------------------------------------
	//  Direct BLE (WinRT)
	//
	//  Read the BLE MAC address that refreshDevices() stored in the
	//  QComboBox item's UserRole (Qt::UserRole).  Call the synchronous
	//  connectToDevice() which blocks until the WinRT coroutine finishes
	//  the GATT handshake or times out (default 8 seconds).
	if (g_pW && g_pW->ui && g_pW->ui->DeviceConnectionTypes->currentText() == g_winrt_ble)
	{
		if (!g_pW->m_bleManager)
		{
			error_msg("ERROR: WinRtBleManager is not initialized");
			return false;
		}

		int cur_idx = g_pW->ui->Devices->currentIndex();
		if (cur_idx < 0 || cur_idx >= g_pW->ui->Devices->count())
		{
			error_msg("ERROR: No BLE device selected in the device list.\nPlease press \"Refresh Devices\" first.");
			return false;
		}

		uint64_t ble_address = g_pW->ui->Devices->itemData(cur_idx).toULongLong();
		if (ble_address == 0)
		{
			error_msg("ERROR: Invalid BLE address stored in the device list.\nPlease press \"Refresh Devices\" first.");
			return false;
		}

		bool ok = g_pW->m_bleManager->connectToDevice(ble_address, 8000);
		if (!ok)
		{
			error_msg(QString("ERROR: Failed to connect to BLE device 0x%1.\n"
				"Check that the device is powered on, within range, and NOT "
				"already paired/locked by another app (e.g. Intiface Central).")
				.arg(ble_address, 0, 16));
		}
		return ok;
	}

	//-----------------------------------------------------
	//  Intiface Central / Buttplug.io  (original path — unchanged)
	//-----------------------------------------------------
	// Connecting to Hismith
	// NOTE: At first start: intiface central

	if (!g_pClient)
	{
		g_pClient = new Client(g_intiface_central_client_url, g_intiface_central_client_port);
		g_pClient->connect(callbackFunction);
	}

	_tmp_got_client_msg = false;
	g_pClient->requestDeviceList();
	g_pClient->startScan();
	while (1) {
		std::this_thread::sleep_for(std::chrono::milliseconds(2000));
		g_pClient->stopScan();
		break;
	}

	g_myDevices = g_pClient->getDevices();

	g_pMyDevice = NULL;
	QString selected_device = g_pW->ui->Devices->itemText(g_pW->ui->Devices->currentIndex());
	for (DeviceClass& dev : g_myDevices)
	{
		if (selected_device == dev.deviceName.c_str())
		{
			g_pMyDevice = &dev;
			res = true;
			break;
		}
	}

	if (g_myDevices.size() == 0)
	{
		if (!_tmp_got_client_msg)
		{
			error_msg(QString("It looks \"Intiface Central\" not started\nor has another client URL: %1 or port: %2\nPlease start and \"Refresh Devices List\"").arg(g_intiface_central_client_url.c_str()).arg(g_intiface_central_client_port));
		}
		else
		{
			error_msg("It Looks no any device connected to \"Intiface Central\".\nPlease connect and \"Refresh Devices List\"");
		}
	}
	else if (!g_pMyDevice)
	{
		error_msg(QString("ERROR: Selected Hismith device is not currently present"));
	}

	return res;
}

void get_performance_with_hismith(int hismith_speed)
{
	double cur_pos;
	int res;
	__int64 msec_video_cur_pos = -1, last_msec_video_prev_pos;
	double abs_cur_pos, abs_prev_pos = 0.0;
	__int64 msec_video_prev_pos = -1, msec_video_start_pos;
	double dpos = 0.0;
	double cur_speed = -1;
	int max_dt_according_webcam_to_get_new_frame_and_speed = 0;
	int max_dt_according_GetTickCount = 0;

	LARGE_INTEGER start_time, cur_time, prev_time, Frequency;
	QueryPerformanceFrequency(&Frequency);

	//-----------------------------------------------------
	// Connecting to Hismith
	// NOTE: At first start: intiface central

	show_msg("Connecting to Hismith...", 120000, MessageType::Clean);

	if (!connect_to_hismith())
	{
		show_msg("", 0, MessageType::Clean);
		return;
	}

	if (g_speed_change_delay_from_settings_file == -1)
	{
		speeds_data all_speeds_data;
		if (!get_speed_statistics_data(all_speeds_data))
		{
			disconnect_from_hismith();
			return;
		}
		g_speed_change_delay = g_avg_time_delay;
	}

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame, bad_frame, prev_frame, res_frame;
	cv::VideoCapture capture;

	if (init_camera(capture))
	{
		show_msg("Getting performance data.\n"
				"It will takes about 5 seconds, please wait...", 120000, MessageType::Clean);

		g_threaded_capture.start(&capture);

		get_new_camera_frame(capture, frame, msec_video_cur_pos);
		last_msec_video_prev_pos = msec_video_cur_pos;
		if (!get_hismith_pos_by_image(frame, cur_pos))
		{
			show_msg("", 0, MessageType::Clean);
			g_threaded_capture.stop();
			g_high_precision_timer_guard.Stop();
			capture.release();
			disconnect_from_hismith();
			return;
		}
		abs_cur_pos = get_abs_to_target_pos(cur_pos, 0);

		hismith_speed = (int)(set_hismith_speed((double)hismith_speed / 100.0) * 100.0);

		get_next_frame_and_cur_speed(capture, frame,
			abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
			msec_video_prev_pos, abs_prev_pos,
			false, NULL, cv::String(), QString(), true, false);

		QueryPerformanceCounter(&cur_time);
		start_time = cur_time;
		msec_video_start_pos = msec_video_cur_pos;

		int num_frames = 0, num_frame_video, num_frame_gtc;
		bool last_get_frame_status = false;
		__int64 max_webcam_time_diff = 0;


		g_threaded_capture.clean_counters();
		int bad_frames = 0, skipped_frames = 0;

		while (1)
		{
			last_msec_video_prev_pos = msec_video_cur_pos;

			//get_new_camera_frame(capture, frame, msec_video_cur_pos);
			//last_get_frame_status = true;

			last_get_frame_status = get_next_frame_and_cur_speed(capture, frame,
				abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
				msec_video_prev_pos, abs_prev_pos,
				false, NULL, cv::String(), QString(), true, false);

			if (!last_get_frame_status)
			{
				break;
			}

			prev_time = cur_time;
			QueryPerformanceCounter(&cur_time);
			num_frames++;

			max_webcam_time_diff = max((cur_time.QuadPart * (__int64)1000) / Frequency.QuadPart - (g_delta_frame_read_time_vs_video_time + msec_video_cur_pos), max_webcam_time_diff);

			if (msec_video_cur_pos - last_msec_video_prev_pos > max_dt_according_webcam_to_get_new_frame_and_speed)
			{
				max_dt_according_webcam_to_get_new_frame_and_speed = msec_video_cur_pos - last_msec_video_prev_pos;
				num_frame_video = num_frames;
			}

			if (time_diff_in_milliseconds(cur_time, prev_time, Frequency) > max_dt_according_GetTickCount)
			{
				max_dt_according_GetTickCount = time_diff_in_milliseconds(cur_time, prev_time, Frequency);
				num_frame_gtc = num_frames;
			}

			if (time_diff_in_milliseconds(cur_time, start_time, Frequency) > 5000)
			{
				break;
			}
		}
		skipped_frames = g_threaded_capture.get_skipped_frames();
		bad_frames = g_threaded_capture.get_bad_frames();

		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();

		show_msg("", 0, MessageType::Clean);

		set_hismith_speed(0.0);
		// event_pump_pause(1000);
		std::this_thread::sleep_for(std::chrono::milliseconds(1000));

		if (num_frames > 0 && last_get_frame_status)
		{
			show_msg(QString("last_get_frame_status: %1\n"
				"max_dt_according_webcam_for_get_new_frame_and_speed:%2 frame_number:%3\n"
				"max_dt_according_QueryPerformanceCounter_for_get_new_frame_and_speed:%4 frame_number:%5\n"
				"avg_dt_according_webcam_for_get_new_frame_and_speed:%6\n"
				"avg_dt_according_QueryPerformanceCounter_for_get_new_frame_and_speed:%7\n"
				"max_webcam_time_diff_from_current_time:%8 + %9 (webcam_end_to_end_latency)\n"
				"device_speed_change_delay:%10\n"
				"analized_frames:%11 skipped_frames:%12 bad_frames:%13\n"
				"avg_get_camera_frames_fps:%14\n"
				"avg_fps_for_get_new_frame_and_speed:%15\n")
				.arg(last_get_frame_status)
				.arg(max_dt_according_webcam_to_get_new_frame_and_speed)
				.arg(num_frame_video)
				.arg(max_dt_according_GetTickCount)
				.arg(num_frame_gtc)
				.arg((int)(msec_video_cur_pos - msec_video_start_pos) / num_frames)
				.arg((int)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) / num_frames)
				.arg(max_webcam_time_diff)
				.arg(g_webcam_end_to_end_latency)
				.arg(g_speed_change_delay)
				.arg(num_frames)
				.arg(skipped_frames)
				.arg(bad_frames)
				.arg(((double)(num_frames + skipped_frames + bad_frames) * 1000.0) / (double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)))
				.arg(((double)num_frames * 1000.0) / (double)(time_diff_in_milliseconds(cur_time, start_time, Frequency)))
				,
				"Performance Results");
		}
	}
	else
	{
		show_msg("", 0, MessageType::Clean);
	}

	disconnect_from_hismith();
}

void get_statistics_with_fredorch(int start_speed, int end_speed, int max_pos)
{
	std::function<void()> cleanup = [] {};
	const int speed_for_measure_dist = 0;
	double cur_pos, cur_pos_start;
	int res;
	__int64 msec_video_cur_pos = -1, msec_video_pos_start;
	double dpos = 0.0;
	int fredorch_speed;

	LARGE_INTEGER get_statistics_start_time, cur_time, Frequency;
	QueryPerformanceFrequency(&Frequency);

	QueryPerformanceCounter(&cur_time);
	get_statistics_start_time = cur_time;

	//-----------------------------------------------------
	// Only the WinRT BLE transport supports the Fredorch F21S.
	if (!g_pW || !g_pW->ui || g_pW->ui->DeviceConnectionTypes->currentText() != g_winrt_ble)
	{
		error_msg("Only the WinRT BLE transport is supported for the Fredorch F21S");
		return cleanup();
	}

	int cur_idx = g_pW->ui->Devices->currentIndex();
	if (cur_idx < 0 || cur_idx >= g_pW->ui->Devices->count())
	{
		error_msg("No BLE device selected in the device list.\nPlease press \"Refresh Devices\" first.");
		return cleanup();
	}

	uint64_t ble_address = g_pW->ui->Devices->itemData(cur_idx).toULongLong();
	if (ble_address == 0)
	{
		error_msg("Invalid BLE address stored in the device list.\nPlease press \"Refresh Devices\" first.");
		return cleanup();
	}

	if (start_speed < 0 || start_speed > end_speed)
	{
		error_msg("ERROR: Fredorch F21S supports speeds from 0 to 14 and Pro has 20 speeds");
		return;
	}

	if (max_pos < 0)
	{
		error_msg("ERROR: Fredorch F21S supports max pos 150 and Pro supports max pos 200");
		return;
	}

	start_speed = g_pW->m_fredorch->clampSpeed(start_speed);
	end_speed = g_pW->m_fredorch->clampSpeed(end_speed);
	max_pos = g_pW->m_fredorch->quantizePosition(max_pos);

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame, prev_frame, res_frame;
	cv::VideoCapture capture;
	CurDirection cur_dir;

	if (!init_camera(capture))
	{
		return cleanup();
	}

	g_threaded_capture.start(&capture);

	cleanup = [&capture, prev = std::move(cleanup)] {
		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();
		prev();
	};

	{
		//-----------------------------------------------------
		// Connecting to Fredorch F21S
		// (the controller sends the Program Mode init sequence on connect)

		show_msg("", 0, MessageType::Clean);
		show_msg(QString("Connecting to Fredorch F21S ..."), 5000, MessageType::Always);

		qDebug().noquote() << QString("run_fredorch_funscript: connect_to_fredorch");
		if (!g_pW->connect_to_fredorch(QString::number(ble_address, 16)))
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: Connect To Fredorch: failed", 5000, MessageType::Always);
			return cleanup();
		}

		cleanup = [prev = std::move(cleanup)] {
			g_pW->disconnect_from_fredorch();
			prev();
		};

		// BLE notification pipeline stability probe: after a warm-reconnect the
		// YXlinksSPP bridge's FFB2 notification pipeline enters a repeating
		// silence/burst cycle lasting ~18 s. Wait for STABLE activity before
		// sending any move/play commands.
		if (!g_pW->fredorch_waitForBleNotifications())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: BLE notification pipeline probe timed out.\nThe device may not respond to commands.", 5000, MessageType::Always);
			return cleanup();
		}

		//-----------------------------------------------------
		// Getting Fredorch F21S zero location

		show_msg("", 0, MessageType::Clean);
		show_msg("Getting Fredorch F21S zero location ...", 5000, MessageType::Always);

		qDebug().noquote() << QString("run_fredorch_funscript: fredorch_moveTo");
		if (!g_pW->fredorch_moveTo(0, {
			{10, 5, 0, 5},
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
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: Getting Fredorch F21S zero location: fredorch_moveTo(...) failed", 5000, MessageType::Always);
			return cleanup();
		}

		if (!g_pW->fredorch_LoopOff())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_LoopOff() failed", 5000, MessageType::Always);
			return cleanup();
		}
		if (!g_pW->fredorch_Play())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_Play() failed", 5000, MessageType::Always);
			return cleanup();
		}

		FredorchFramesData::clear();
		if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true, true))
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
			return cleanup();
		}
		is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, false);

		do
		{
			if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
			{
				show_msg("", 0, MessageType::Clean);
				show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
				return cleanup();
			}
		} while (!is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, true) && !g_stop_run);

		if (!g_pW->fredorch_Pause())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_Pause() failed", 5000, MessageType::Always);
			return cleanup();
		}

		FredorchFramesData::clear();
		if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true, true))
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
			return cleanup();
		}
	}

	int results_size = g_webcam_fps * 100, result_id;
	std::vector<fredorch_statistics_data> results(results_size);

	show_msg("", 0, MessageType::Clean);
	show_msg(QString(
		"It can takes up to ~13 minutes for speed range 0-14.\n"
		"It will get data for speed from range: %2-%3")
		.arg(start_speed)
		.arg(end_speed), 3000, MessageType::Always);

	if (g_stop_run)
	{
		return cleanup();
	}

	if ( (start_speed <= speed_for_measure_dist) && (end_speed >= speed_for_measure_dist) )
	{
		for (int end_pos = 10; end_pos <= max_pos; end_pos += 10)
		{
			if (g_stop_run)
			{
				show_msg("Stoped to get statistics data.", 5000);
				return cleanup();
			}

			if (end_pos > 10)
			{
				show_msg("", 0, MessageType::Clean);
			}
			show_msg(QString("Starting to get data for the distances between positions 0 -> %1 ...")
				.arg(end_pos),
				3000, MessageType::Always);

			result_id = 0;

			if (!g_pW->fredorch_moveTo(0,
				{
					{end_pos, speed_for_measure_dist, 0, speed_for_measure_dist},
					{end_pos, speed_for_measure_dist, 0, speed_for_measure_dist}
				}))
			{
				error_msg("fredorch_moveTo(...) failed");
				return cleanup();
			}
			g_pW->fredorch_LoopOff();
			g_pW->fredorch_Play();

			if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true))
			{
				error_msg("get_fredorch_next_frame_and_cur_direction(...) failed");
				return cleanup();
			}
			msec_video_pos_start = msec_video_cur_pos;
			cur_pos_start = cur_pos;
			is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, false);

			do
			{
				if (g_stop_run)
				{
					show_msg("Stoped to get statistics data.", 5000);
					return cleanup();
				}

				if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true))
				{
					error_msg("get_fredorch_next_frame_and_cur_direction(...) failed");
					return cleanup();
				}

				if (result_id < results_size)
				{
					results[result_id].pos = cur_pos - cur_pos_start;
					results[result_id].time_ms = msec_video_cur_pos - msec_video_pos_start;
					result_id++;
				}
				else
				{
					break;
				}
			} while (!is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, true) && !g_stop_run);

			if (!g_pW->fredorch_Pause())
			{
				show_msg("", 0, MessageType::Clean);
				show_msg("fredorch_Pause() failed", 5000, MessageType::Always);
				return cleanup();
			}

			QDomDocument document;
			QDomElement root = document.createElement("speed_statistics_data");
			document.appendChild(root);

			QString result_str;
			for (int i = 0; i < result_id; i++)
			{
				QDomElement sub_data = document.createElement(QString("sub_data_%1").arg(i));
				sub_data.setAttribute("pos", results[i].pos);
				sub_data.setAttribute("time_ms", results[i].time_ms);
				root.appendChild(sub_data);
			}

			QFile file(g_root_dir + QString("\\data\\fredorch_positions_statistics_data_%1.txt")
				.arg(end_pos));
			if (file.open(QFile::WriteOnly | QFile::Text))
			{
				QTextStream ts(&file);
				ts << document.toString();
				file.flush();
				file.close();
			}
		}
	}

	for (fredorch_speed = start_speed; fredorch_speed <= end_speed; fredorch_speed++)
	{
		if (g_stop_run)
		{
			show_msg("Stoped to get statistics data.", 5000);
			return cleanup();
		}

		result_id = 0;

		show_msg("", 0, MessageType::Clean);
		show_msg(QString("Starting to get data for speed %1 with max position %2 ...")
			.arg(fredorch_speed)
			.arg(max_pos),
			3000, MessageType::Always);

		if (fredorch_speed <= 3)
		{
			if (!g_pW->fredorch_moveTo(0,
				{
					{max_pos, fredorch_speed, 0, fredorch_speed},
					{max_pos, fredorch_speed, 0, fredorch_speed}
				}))
			{
				error_msg("fredorch_moveTo(...) failed");
				return cleanup();
			}
		}
		else
		{
			if (!g_pW->fredorch_moveTo(0,
				{
					{max_pos, fredorch_speed, 0, fredorch_speed},
					{max_pos, fredorch_speed, 0, fredorch_speed},
					{max_pos, fredorch_speed, 0, fredorch_speed},
					{max_pos, fredorch_speed, 0, fredorch_speed},
					{max_pos, fredorch_speed, 0, fredorch_speed}
				}))
			{
				error_msg("fredorch_moveTo(...) failed");
				return cleanup();
			}
		}
		g_pW->fredorch_LoopOff();
		g_pW->fredorch_Play();

		if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true))
		{
			error_msg("get_fredorch_next_frame_and_cur_direction(...) failed");
			return cleanup();
		}
		msec_video_pos_start = msec_video_cur_pos;
		cur_pos_start = cur_pos;
		is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, false);

		do
		{
			if (g_stop_run)
			{
				show_msg("Stoped to get statistics data.", 5000);
				return cleanup();
			}

			if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true))
			{
				error_msg("get_fredorch_next_frame_and_cur_direction(...) failed");
				return cleanup();
			}

			if (result_id < results_size)
			{
				results[result_id].pos = cur_pos - cur_pos_start;
				results[result_id].time_ms = msec_video_cur_pos - msec_video_pos_start;
				result_id++;
			}
			else
			{
				break;
			}
		} while (!is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, true) && !g_stop_run);

		if (!g_pW->fredorch_Pause())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_Pause() failed", 5000, MessageType::Always);
			return cleanup();
		}

		QDomDocument document;
		QDomElement root = document.createElement("speed_statistics_data");
		document.appendChild(root);

		QString result_str;
		for (int i = 0; i < result_id; i++)
		{
			QDomElement sub_data = document.createElement(QString("sub_data_%1").arg(i));
			sub_data.setAttribute("pos", results[i].pos);
			sub_data.setAttribute("time_ms", results[i].time_ms);
			root.appendChild(sub_data);
		}

		QFile file(g_root_dir + QString("\\data\\fredorch_speed_statistics_data_%1.txt")
			.arg(fredorch_speed));
		if (file.open(QFile::WriteOnly | QFile::Text))
		{
			QTextStream ts(&file);
			ts << document.toString();
			file.flush();
			file.close();
		}
	}


	QueryPerformanceCounter(&cur_time);
	show_msg(QString("All was done for time: %1 !").arg(VideoTimeToStr(time_diff_in_milliseconds(cur_time, get_statistics_start_time, Frequency)).c_str()), "Get Statistics Data");

	return cleanup();
}

void get_statistics_with_hismith(int start_speed, int end_speed)
{
	double cur_pos;
	int res;
	__int64 msec_video_cur_pos = -1, msec_video_prev_pos = -1, msec_video_start_pos;
	__int64 frame_time_in_ms, start_time_in_ms, prev_frame_time_in_ms, delta_frame_read_time_vs_video_time;
	double abs_cur_pos, abs_prev_pos = 0.0, last_abs_prev_pos;
	double dpos = 0.0;
	double cur_speed = -1;
	int max_dt_according_webcam_to_get_new_frame_and_speed = 0;
	int max_dt_according_GetTickCount = 0;
	int hismith_speed;

	if (g_stop_run || start_speed < 1 || start_speed > end_speed || end_speed > 100)
	{
		return;
	}

	LARGE_INTEGER get_statistics_start_time, start_time, cur_time, Frequency;
	QueryPerformanceFrequency(&Frequency);

	QueryPerformanceCounter(&get_statistics_start_time);

	//-----------------------------------------------------
	// Connecting to Hismith
	// NOTE: At first start: intiface central

	if (!connect_to_hismith())
	{
		return;
	}

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame, bad_frame, prev_frame, res_frame;
	cv::VideoCapture capture;

	if (init_camera(capture))
	{
		g_threaded_capture.start(&capture, 8);

		show_msg("", 0, MessageType::Clean);

		if (g_stop_run)
		{
			disconnect_from_hismith();
			g_threaded_capture.stop();
			g_high_precision_timer_guard.Stop();
			capture.release();
			show_msg("Stoped to get statistics data.", 5000);
			return;
		}

		get_new_camera_frame(capture, frame, msec_video_cur_pos);
		if (!get_hismith_pos_by_image(frame, cur_pos))
		{
			g_high_precision_timer_guard.Stop();
			capture.release();
			return;
		}
		abs_cur_pos = get_abs_to_target_pos(cur_pos, 0);

		int results_size = g_webcam_fps * 100, result_id;
		std::vector<statistics_data> results(results_size);

		QueryPerformanceCounter(&cur_time);
		start_time = cur_time;

		show_msg("", 0, MessageType::Clean);
		show_msg(QString(
			"IMPORTANT: For get correct results you need to get at first correct: Webcam End-to-End Latency\n"
			"It can takes ~%1 minutes, please wait...\n"
			"It will get data for speed from range: %2-%3")
			.arg(((20 * (end_speed - start_speed + 1)) + 99) / 100)
			.arg(start_speed)
			.arg(end_speed), 10000, MessageType::Always);

		while ( ((int)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) < 10000) && !g_stop_run)
		{
			get_next_frame_and_cur_speed(capture, frame,
				abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
				msec_video_prev_pos, abs_prev_pos);
			QueryPerformanceCounter(&cur_time);
		}

		if (g_stop_run)
		{
			disconnect_from_hismith();
			g_threaded_capture.stop();
			g_high_precision_timer_guard.Stop();
			capture.release();
			show_msg("Stoped to get statistics data.", 5000);
			return;
		}

		for (hismith_speed = start_speed; hismith_speed <= end_speed; hismith_speed++)
		{
			bool need_restart;

			do
			{
				show_msg("", 0, MessageType::Clean);
				show_msg(QString("Starting to get data for speed %1 ...").arg(hismith_speed), 2000, MessageType::Always);

				set_hismith_speed(0.0);

				QueryPerformanceCounter(&cur_time);
				start_time = cur_time;
				while ( (((int)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) < 3000) || (cur_speed > 10)) && !g_stop_run)
				{
					get_next_frame_and_cur_speed(capture, frame,
						abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
						msec_video_prev_pos, abs_prev_pos);
					QueryPerformanceCounter(&cur_time);
				}

				if (g_stop_run)
				{
					disconnect_from_hismith();
					g_threaded_capture.stop();
					g_high_precision_timer_guard.Stop();
					capture.release();
					show_msg("Stoped to get statistics data.", 5000);
					return;
				}

				need_restart = false;

				result_id = 0;
				QueryPerformanceCounter(&cur_time);
				start_time = cur_time;
				delta_frame_read_time_vs_video_time = g_delta_frame_read_time_vs_video_time;
				start_time_in_ms = (start_time.QuadPart * 1000) / g_frequency.QuadPart;
				prev_frame_time_in_ms = start_time_in_ms;
				last_abs_prev_pos = abs_cur_pos;

				// Unified transport dispatch - works for both BLE and Buttplug.
				set_hismith_speed((double)hismith_speed / 100.0);

				while ( ((int)(time_diff_in_milliseconds(cur_time, start_time, Frequency)) < 7000) && !g_stop_run )
				{
					if (!get_next_frame_and_cur_speed(capture, frame,
						abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
						msec_video_prev_pos, abs_prev_pos,
						false, NULL, cv::String(), QString(), true))
					{
						need_restart = true;
						break;
					}

					QueryPerformanceCounter(&cur_time);
					frame_time_in_ms = delta_frame_read_time_vs_video_time + msec_video_cur_pos - g_webcam_end_to_end_latency;

					if (frame_time_in_ms > start_time_in_ms)
					{
						if (result_id < results_size)
						{
							results[result_id].dpos = max(abs_cur_pos - last_abs_prev_pos, 0);
							// The first 'dt_gtc' will (can) be negative because the camera has input lag.
							results[result_id].dt_gtc = frame_time_in_ms - prev_frame_time_in_ms;
							prev_frame_time_in_ms = frame_time_in_ms;
							last_abs_prev_pos = abs_cur_pos;
							result_id++;
						}
						else
						{
							break;
						}
					}
					else
					{
						last_abs_prev_pos = abs_cur_pos;
					}
				}

				if (g_stop_run)
				{
					set_hismith_speed(0.0);
					// event_pump_pause(1000);
					std::this_thread::sleep_for(std::chrono::milliseconds(1000));
					disconnect_from_hismith();
					g_threaded_capture.stop();
					g_high_precision_timer_guard.Stop();
					capture.release();
					show_msg("Stoped to get statistics data.", 5000);
					return;
				}

				if (need_restart)
				{
					continue;
				}

				QDomDocument document;
				QDomElement root = document.createElement("speed_statistics_data");
				document.appendChild(root);

				QString result_str;
				for (int i = 0; i < result_id; i++)
				{
					QDomElement sub_data = document.createElement(QString("sub_data_%1").arg(i));
					sub_data.setAttribute("dpos", results[i].dpos);
					sub_data.setAttribute("dt_gtc", results[i].dt_gtc);
					root.appendChild(sub_data);
				}

				QFile file(g_root_dir + QString("\\data\\speed_statistics_data_%1.txt").arg(hismith_speed));
				if (file.open(QFile::WriteOnly | QFile::Text))
				{
					QTextStream ts(&file);
					ts << document.toString();
					file.flush();
					file.close();
				}
			} while (need_restart);
		}
	}

	disconnect_from_hismith();
	g_threaded_capture.stop();
	g_high_precision_timer_guard.Stop();
	capture.release();

	QueryPerformanceCounter(&cur_time);
	show_msg(QString("All was done for time: %1 !").arg(VideoTimeToStr(time_diff_in_milliseconds(cur_time, get_statistics_start_time, Frequency)).c_str()), "Get Statistics Data");
}

void test_hismith(int hismith_speed)
{
	double cur_pos;
	int res;
	__int64 msec_video_cur_pos = -1, last_msec_video_prev_pos;
	double abs_cur_pos, abs_prev_pos = 0.0;
	__int64 msec_video_prev_pos = -1;
	double dpos = 0.0;
	double cur_speed = -1;

	g_ccxlcx_lh_ratio = -1.0;
	g_max_ccxlcx_lh_ratio_prev_to_cur_dif = -1.0;

	//-----------------------------------------------------
	// Connecting to Hismith
	// NOTE: At first start: intiface central

	show_msg("Connecting to Hismith...", 120000, MessageType::Clean);

	if (!connect_to_hismith())
	{
		show_msg("", 0, MessageType::Clean);
		return;
	}

	if (g_speed_change_delay_from_settings_file == -1)
	{
		speeds_data all_speeds_data;
		if (!get_speed_statistics_data(all_speeds_data))
		{
			disconnect_from_hismith();
			return;
		}
		g_speed_change_delay = g_avg_time_delay;
	}

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame, prev_frame, res_frame;
	cv::VideoCapture capture;

	if (init_camera(capture))
	{
		g_threaded_capture.start(&capture);

		get_new_camera_frame(capture, frame, msec_video_cur_pos);
		last_msec_video_prev_pos = msec_video_cur_pos;
		if (!get_hismith_pos_by_image(frame, cur_pos))
		{
			g_threaded_capture.stop();
			g_high_precision_timer_guard.Stop();
			capture.release();
			// Clean up: make sure the Hismith is released regardless of transport.
			disconnect_from_hismith();
			return;
		}
		abs_cur_pos = get_abs_to_target_pos(cur_pos, 0);
	}

	show_msg("", 0, MessageType::Clean);

	//-----------------------------------------------------
	// Moving Hismith and checking get_hismith_pos_by_image

	if (capture.isOpened())
	{
		hismith_speed = (int)(set_hismith_speed((double)hismith_speed/ 100.0)*100.0);

		std::vector<QPair<__int64, int>> collected_data;
		QString add_data;
		cv::String title("Test Webcam+Hismith");

		cv::namedWindow(title, 1);
		cv::setWindowProperty(title, cv::WND_PROP_TOPMOST, 1);
		int sw = (int)GetSystemMetrics(SM_CXSCREEN);
		int sh = (int)GetSystemMetrics(SM_CYSCREEN);
		cv::moveWindow(title, (sw - g_webcam_frame_width) / 2, (sh - g_webcam_frame_height) / 2);

		while (1)
		{
			last_msec_video_prev_pos = msec_video_cur_pos;
			if (!get_next_frame_and_cur_speed(capture, frame,
				abs_cur_pos, cur_pos, msec_video_cur_pos, cur_speed,
				msec_video_prev_pos, abs_prev_pos, true, &res_frame, title, add_data, true, false))
			{
				break;
			}

			if (last_msec_video_prev_pos <= ((msec_video_cur_pos / 1000) * 1000))
			{
				collected_data.push_back(QPair<__int64, int>(msec_video_cur_pos, abs_cur_pos));

				if (collected_data.size() >= 10)
				{
					double avg_speed = (double)((collected_data[collected_data.size()-1].second - collected_data[collected_data.size() - 10].second) * 1000.0) / (double)(collected_data[collected_data.size() - 1].first - collected_data[collected_data.size() - 10].first);

					add_data = QString("rotation_speed_total_average for the last 10 seconds: %1\nset_hismith_speed: %2\n").arg(avg_speed).arg(hismith_speed);
				}
			}

			int key = cv::waitKey(1);

			if ( (key == 27 /* Esc key */) ||
				(cv::getWindowProperty(title, cv::WND_PROP_VISIBLE) != 1.0) )
			{
				save_BGR_image(frame, g_root_dir + "\\res_data\\orig.bmp");
				save_BGR_image(res_frame, g_root_dir + "\\res_data\\res.bmp");
				break;
			}
		}

		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();
	}

	disconnect_from_hismith();
	cv::destroyAllWindows();
}

void test_FredorchF21S()
{
	std::function<void()> cleanup = [] {};
	double cur_pos;

	//-----------------------------------------------------
	// Only the WinRT BLE transport supports the Fredorch F21S.
	if (!g_pW || !g_pW->ui || g_pW->ui->DeviceConnectionTypes->currentText() != g_winrt_ble)
	{
		error_msg("test_FredorchF21S: only the WinRT BLE transport is supported for the Fredorch F21S");
		return cleanup();
	}

	int cur_idx = g_pW->ui->Devices->currentIndex();
	if (cur_idx < 0 || cur_idx >= g_pW->ui->Devices->count())
	{
		error_msg("test_FredorchF21S: no BLE device selected in the device list.\nPlease press \"Refresh Devices\" first.");
		return cleanup();
	}

	uint64_t ble_address = g_pW->ui->Devices->itemData(cur_idx).toULongLong();
	if (ble_address == 0)
	{
		error_msg("test_FredorchF21S: invalid BLE address stored in the device list.\nPlease press \"Refresh Devices\" first.");
		return cleanup();
	}

	//-----------------------------------------------------
	// Connecting to Webcam

	cv::Mat frame, prev_frame, res_frame;
	__int64 msec_video_cur_pos = -1, last_msec_video_prev_pos;
	cv::VideoCapture capture;
	CurDirection cur_dir;

	if (!init_camera(capture))
	{
		return cleanup();
	}

	g_threaded_capture.start(&capture);

	cleanup = [&capture, prev = std::move(cleanup)] {
		g_threaded_capture.stop();
		g_high_precision_timer_guard.Stop();
		capture.release();
		prev();
	};

	{
		//-----------------------------------------------------
		// Connecting to Fredorch F21S
		// (the controller sends the Program Mode init sequence on connect)

		show_msg("", 0, MessageType::Clean);
		show_msg(QString("Connecting to Fredorch F21S ..."), 5000, MessageType::Always);

		qDebug().noquote() << QString("run_fredorch_funscript: connect_to_fredorch");
		if (!g_pW->connect_to_fredorch(QString::number(ble_address, 16)))
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: Connect To Fredorch: failed", 5000, MessageType::Always);
			return cleanup();
		}

		cleanup = [prev = std::move(cleanup)] {
			g_pW->disconnect_from_fredorch();
			prev();
		};

		// BLE notification pipeline stability probe: after a warm-reconnect the
		// YXlinksSPP bridge's FFB2 notification pipeline enters a repeating
		// silence/burst cycle lasting ~18 s. Wait for STABLE activity before
		// sending any move/play commands.
		if (!g_pW->fredorch_waitForBleNotifications())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: BLE notification pipeline probe timed out.\nThe device may not respond to commands.", 5000, MessageType::Always);
			return cleanup();
		}

		//-----------------------------------------------------
		// Getting Fredorch F21S zero location

		show_msg("", 0, MessageType::Clean);
		show_msg("Getting Fredorch F21S zero location ...", 5000, MessageType::Always);

		qDebug().noquote() << QString("run_fredorch_funscript: fredorch_moveTo");
		if (!g_pW->fredorch_moveTo(0, {
			{10, 5, 0, 5},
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
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: Getting Fredorch F21S zero location: fredorch_moveTo(...) failed", 5000, MessageType::Always);
			return cleanup();
		}

		if (!g_pW->fredorch_LoopOff())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_LoopOff() failed", 5000, MessageType::Always);
			return cleanup();
		}
		if (!g_pW->fredorch_Play())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_Play() failed", 5000, MessageType::Always);
			return cleanup();
		}

		FredorchFramesData::clear();
		if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true, true))
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
			return cleanup();
		}
		is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, false);

		do
		{
			if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir))
			{
				show_msg("", 0, MessageType::Clean);
				show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
				return cleanup();
			}
		} while (!is_fredorch_position_stalled(cur_pos, msec_video_cur_pos, true) && !g_stop_run);

		if (!g_pW->fredorch_Pause())
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("fredorch_Pause() failed", 5000, MessageType::Always);
			return cleanup();
		}

		FredorchFramesData::clear();
		if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, false, NULL, "", "", true, true))
		{
			show_msg("", 0, MessageType::Clean);
			show_msg("ERROR: get_fredorch_next_frame_and_cur_direction(...) failed", 5000, MessageType::Always);
			return cleanup();
		}
	}

	show_msg("", 0, MessageType::Clean);

	QString add_data;
	cv::String title("Test Webcam+Fredorch F21S");

	cv::namedWindow(title, 1);
	cv::setWindowProperty(title, cv::WND_PROP_TOPMOST, 1);
	int sw = (int)GetSystemMetrics(SM_CXSCREEN);
	int sh = (int)GetSystemMetrics(SM_CYSCREEN);
	cv::moveWindow(title, (sw - g_webcam_frame_width) / 2, (sh - g_webcam_frame_height) / 2);

	cleanup = [prev = std::move(cleanup)] {
		cv::destroyAllWindows();
		prev();
	};

	if (!g_pW->fredorch_moveTo(0, { {g_max_device_pos, 5, 0, 5} }))
	{
		error_msg("fredorch_moveTo(...) failed");
		return cleanup();
	}
	if (!g_pW->fredorch_LoopOn())
	{
		show_msg("", 0, MessageType::Clean);
		show_msg("fredorch_LoopOn() failed", 5000, MessageType::Always);
		return cleanup();
	}
	if (!g_pW->fredorch_Play())
	{
		show_msg("", 0, MessageType::Clean);
		show_msg("fredorch_Play() failed", 5000, MessageType::Always);
		return cleanup();
	}

	while (1)
	{
		get_new_camera_frame(capture, frame, msec_video_cur_pos);
		last_msec_video_prev_pos = msec_video_cur_pos;

		if (!get_fredorch_next_frame_and_cur_direction(capture, frame, cur_pos, msec_video_cur_pos, cur_dir, NULL, false, true, &res_frame, title, add_data, true))
		{
			break;
		}

		int key = cv::waitKey(1);

		if ( (key == 27 /* Esc key */) ||
			(cv::getWindowProperty(title, cv::WND_PROP_VISIBLE) != 1.0) )
		{
			save_BGR_image(frame, g_root_dir + "\\res_data\\orig.bmp");
			save_BGR_image(res_frame, g_root_dir + "\\res_data\\res.bmp");
			break;
		}
	}

	return cleanup();
}

void xmlToLinearList(const QDomElement& element, const QString& currentPath, QList<QPair<QString, QString>>& dataList) {
	QDomNode n = element.firstChild();
	bool hasChildElements = false;

	while (!n.isNull()) {
		QDomElement e = n.toElement();
		if (!e.isNull()) {
			hasChildElements = true;
			QString newPath = currentPath.isEmpty() ? e.tagName() : currentPath + "/" + e.tagName();
			xmlToLinearList(e, newPath, dataList);
		}
		n = n.nextSibling();
	}

	if (!hasChildElements && !currentPath.isEmpty()) {
		dataList.append({ currentPath, element.text().trimmed() });
	}
}

void linearListToXml(QDomDocument& doc, QDomElement& root, const QList<QPair<QString, QString>>& dataList) {
	for (const auto& pair : dataList) {
		QString key = pair.first;
		QString value = pair.second;

		QStringList parts = key.split('/');
		QDomElement currentElem = root;

		for (int i = 0; i < parts.size(); ++i) {
			QString part = parts[i];

			QDomElement child = currentElem.firstChildElement(part);
			if (child.isNull()) {
				child = doc.createElement(part);
				currentElem.appendChild(child);
			}

			currentElem = child;

			if (i == parts.size() - 1) {
				while (currentElem.hasChildNodes()) {
					currentElem.removeChild(currentElem.firstChild());
				}
				currentElem.appendChild(doc.createTextNode(value));
			}
		}
	}
}

void SaveSettings()
{
	QString fpath = g_root_dir + "\\settings.xml";
	QFile xmlFile(fpath);
	if (!xmlFile.open(QFile::WriteOnly | QFile::Text))
	{
		xmlFile.close();
		error_msg(QString("ERROR: can't open settings file for write: %1").arg(fpath));
		return;
	}

	QTextStream xmlContent(&xmlFile);

	QDomDocument document;
	QDomElement root, elem;

	root = document.createElement("settings");
	document.appendChild(root);

	g_functions_move_in_out_variant = g_pW->ui->functionsMoveInOutVariants->currentIndex() + 1;
	QString selected_webcam = g_pW->ui->Webcams->itemText(g_pW->ui->Webcams->currentIndex());
	QString selected_device = g_pW->ui->Devices->itemText(g_pW->ui->Devices->currentIndex());

	QList<QPair<QString, QString>> data_list;

	data_list.append({ "linear_actuator_types/Hismith/max_allowed_hismith_speed", QString::number(g_max_allowed_hismith_speed) });
	data_list.append({ "linear_actuator_types/Hismith/hismith_speed_for_set_initial_pos", QString::number(g_hismith_speed_for_set_initial_pos) });
	data_list.append({ "linear_actuator_types/Hismith/min_funscript_relative_move", QString::number(g_min_funscript_relative_move) });
	data_list.append({ "use_modify_funscript_functions", QString::number(g_modify_funscript ? 1 : 0) });
	data_list.append({ "functions_move_variants", g_modify_funscript_function_move_variants });
	data_list.append({ "functions_move_in_out_variants", g_modify_funscript_function_move_in_out_variants });
	data_list.append({ "functions_move_in_out_variant", QString::number(g_functions_move_in_out_variant) });
	data_list.append({ "linear_actuator_types/Hismith/dt_for_get_cur_speed", QString::number(g_dt_for_get_cur_speed) });
	data_list.append({ "linear_actuator_types/Hismith/min_dt_between_speed_changes", QString::number(g_min_dt_between_speed_changes) });
	data_list.append({ "linear_actuator_types/Hismith/min_dt_start_for_speed_40", QString::number(g_min_dt_start_for_speed_40) });
	data_list.append({ "linear_actuator_types/Hismith/speed_change_delay", QString::number(g_speed_change_delay_from_settings_file) });
	data_list.append({ "cpu_freezes_timeout", QString::number(g_cpu_freezes_timeout) });
	data_list.append({ "search_ble_devices_timeout", QString::number(g_search_ble_devices_timeout) });
	data_list.append({ "funscript_time_shift_ms", QString::number(g_funscript_time_shift_ms_default) });
	data_list.append({ "funscript_time_shift_delta_ms", QString::number(g_funscript_time_shift_delta_ms) });

	data_list.append({ "linear_actuator_types/Hismith/min_search_pos_dif", QString::number(g_min_search_pos_dif) });
	data_list.append({ "linear_actuator_types/Hismith/max_search_pos_dif", QString::number(g_max_search_pos_dif) });

	data_list.append({ "B_range", QString("[%1-%2][%3-%4][%5-%6]")
												.arg(g_B_range[0][0])
												.arg(g_B_range[0][1])
												.arg(g_B_range[1][0])
												.arg(g_B_range[1][1])
												.arg(g_B_range[2][0])
												.arg(g_B_range[2][1]) });

	data_list.append({ "G_range", QString("[%1-%2][%3-%4][%5-%6]")
												.arg(g_G_range[0][0])
												.arg(g_G_range[0][1])
												.arg(g_G_range[1][0])
												.arg(g_G_range[1][1])
												.arg(g_G_range[2][0])
												.arg(g_G_range[2][1]) });

	data_list.append({ "linear_actuator_types/Hismith/max_telescopic_motor_rocker_arm_proportions", QString::number(g_max_telescopic_motor_rocker_arm_proportions) });
	data_list.append({ "linear_actuator_types/Hismith/min_telescopic_motor_rocker_arm_center_x_proportions", QString::number(g_min_telescopic_motor_rocker_arm_center_x_proportions) });
	data_list.append({ "linear_actuator_types/Hismith/max_telescopic_motor_rocker_arm_center_x_proportions", QString::number(g_max_telescopic_motor_rocker_arm_center_x_proportions) });

	data_list.append({ "req_webcam_name", selected_webcam });
	data_list.append({ "webcam_frame_width", QString::number(g_webcam_frame_width) });
	data_list.append({ "webcam_frame_height", QString::number(g_webcam_frame_height) });
	data_list.append({ "webcam_fps", QString::number(g_webcam_fps) });
	data_list.append({ "webcam_focus", QString::number(g_webcam_focus) });
	data_list.append({ "webcam_exposure", QString::number(g_webcam_exposure) });
	data_list.append({ "webcam_end_to_end_latency", QString::number(g_webcam_end_to_end_latency) });

	data_list.append({ "intiface_central_client_url", QString(g_intiface_central_client_url.c_str()) });
	data_list.append({ "intiface_central_client_port", QString::number(g_intiface_central_client_port) });
	data_list.append({ "linear_actuator_device_name", selected_device });

	data_list.append({ "linear_actuator_types/FredorchF21S/max_device_pos", QString::number(g_max_device_pos.load()) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_segments", QString::number(g_max_segments) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_segments_between_plateaus", QString::number(g_max_segments_between_plateaus) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_originspeed_diff", QString::number(g_max_originspeed_diff) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_planned_time_deviation", QString::number(g_max_planned_time_deviation) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_planned_time_deviation_with_hold_zones", QString::number(g_max_planned_time_deviation_with_hold_zones) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_result_time_deviation", QString::number(g_max_result_time_deviation) });
	data_list.append({ "linear_actuator_types/FredorchF21S/add_available_time_on_max_speed_forward_ms", QString::number(g_add_available_time_on_max_speed_forward_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/add_available_time_on_max_speed_backward_ms", QString::number(g_add_available_time_on_max_speed_backward_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_plateau_planned_ms", QString::number(g_min_plateau_planned_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_plateau_result_ms", QString::number(g_min_plateau_result_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_move_duration_near_plateau_planned_ms", QString::number(g_min_move_duration_near_plateau_planned_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_move_duration_near_plateau_result_ms", QString::number(g_min_move_duration_near_plateau_result_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_stroke_duration_planned_ms", QString::number(g_min_stroke_duration_planned_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_stroke_duration_result_ms", QString::number(g_min_stroke_duration_result_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_time_reserve_for_set_single_slot", QString::number(g_min_time_reserve_for_set_single_slot) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_stroke_wait_from_start_ms", QString::number(g_min_stroke_wait_from_start_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_segment_duration_forward_ms", QString::number(g_min_segment_duration_forward_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_segment_duration_backward_ms", QString::number(g_min_segment_duration_backward_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_stroke_delay_until_the_end_ms", QString::number(g_max_stroke_delay_until_the_end_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/min_time_offset_from_expected_time_to_action_start_ms_for_dir_check", QString::number(g_min_time_offset_from_expected_time_to_action_start_ms_for_dir_check) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_hold_zone_epsilon", QString::number(g_max_hold_zone_epsilon) });
	data_list.append({ "linear_actuator_types/FredorchF21S/fredorch_start_delay", QString::number(g_fredorch_start_delay) });
	data_list.append({ "linear_actuator_types/FredorchF21S/fredorch_get_video_play_run_status_delay", QString::number(g_fredorch_get_video_play_run_status_delay) });
	data_list.append({ "linear_actuator_types/FredorchF21S/delta_move_end_wait", QString::number(g_delta_move_end_wait) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_pos_diff_on_single_move_mm", QString::number(g_max_pos_diff_on_single_move_mm) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_finished_stroke_end_video_time_dif_ms", QString::number(g_max_finished_stroke_end_video_time_dif_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/final_stroke_wait", QString::number(dt_final_stroke_wait) });
	data_list.append({ "linear_actuator_types/FredorchF21S/max_peak_diff_err", QString::number(g_max_peak_diff_err) });
	data_list.append({ "linear_actuator_types/FredorchF21S/direction_noise_threshold", QString::number(g_direction_noise_threshold) });
	data_list.append({ "linear_actuator_types/FredorchF21S/direction_max_look_back_ms", QString::number(g_direction_max_look_back_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/find_turnaround_peak_noise_threshold", QString::number(g_find_turnaround_peak_noise_threshold) });
	data_list.append({ "linear_actuator_types/FredorchF21S/find_turnaround_expected_peak_time_max_look_back_ms", QString::number(g_find_turnaround_expected_peak_time_max_look_back_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/stalled_noise_threshold", QString::number(g_stalled_noise_threshold) });
	data_list.append({ "linear_actuator_types/FredorchF21S/stalled_max_dtime_ms", QString::number(g_stalled_max_dtime_ms) });
	data_list.append({ "linear_actuator_types/FredorchF21S/stalled_min_dtime_ms", QString::number(g_stalled_min_dtime_ms) });

	data_list.append({ "video_player_types/VLC/url", g_vlc_url });
	data_list.append({ "video_player_types/VLC/port", QString::number(g_vlc_port) });
	data_list.append({ "video_player_types/VLC/password", g_vlc_password });

	data_list.append({ "video_player_types/RVP/url", g_rvp_url });
	data_list.append({ "video_player_types/RVP/port", QString::number(g_rvp_port) });

	data_list.append({ "video_player_types/HereSphere/ip_address", g_HereSphere_ip_address });
	data_list.append({ "video_player_types/HereSphere/port", QString::number(g_HereSphere_port) });

	g_video_player_type = VideoPlayerTypesUtils::from_string(g_pW->ui->videoPlayerType->currentText());
	data_list.append({ "video_player_type", VideoPlayerTypesUtils::to_string(g_video_player_type) });

	data_list.append({ "device_connection_type", g_device_connection_type });
	data_list.append({ "active_linear_actuator_type_index", QString::number(g_pW->ui->tabWidgetForDeviceTypes->currentIndex()) });

	data_list.append({ "align_to_p_cores", QString::number(::ThreadAffinity::g_align_to_p_cores.load() ? 1 : 0)});

	data_list.append({ "hotkey_stop", g_hotkey_stop });
	data_list.append({ "hotkey_pause", g_hotkey_pause });
	data_list.append({ "hotkey_resume", g_hotkey_resume });
	data_list.append({ "hotkey_use_modify_funscript_functions", g_hotkey_use_modify_funscript_functions });
	data_list.append({ "hotkey_funscript_time_shift_up", g_hotkey_funscript_time_shift_up });
	data_list.append({ "hotkey_funscript_time_shift_down", g_hotkey_funscript_time_shift_down });
	data_list.append({ "hotkey_max_device_pos_up", g_hotkey_max_device_pos_up });
	data_list.append({ "hotkey_max_device_pos_down", g_hotkey_max_device_pos_down });

	linearListToXml(document, root, data_list);

	xmlContent << document.toString();
	xmlFile.flush();
	xmlFile.close();
}

bool LoadSettings()
{
	bool res = false;
	QDomDocument doc("data");
	QString fpath = g_root_dir + "\\settings.xml";
	QFile xmlFile(fpath);
	if (!xmlFile.open(QIODevice::ReadOnly))
	{
		error_msg(QString("ERROR: can't open settings file for read: %1").arg(fpath));
		return res;
	}

	{
		QString err_msg;
		int err_line, err_column;
		if (!doc.setContent(&xmlFile, &err_msg, &err_line, &err_column)) {
			error_msg(QString("ERROR: failed to parse xml file: %1\nline:%2 column:%3\nerror_msg:\n%4").arg(fpath).arg(err_line).arg(err_column).arg(err_msg));
			xmlFile.close();
			return res;
		}
	}
	xmlFile.close();

	QList<QPair<QString, QString>> data_list;
	QDomElement docElem = doc.documentElement();
	xmlToLinearList(docElem, "", data_list);
	QHash<QString, QString> data_map(data_list.begin(), data_list.end());

	g_max_allowed_hismith_speed = data_map["linear_actuator_types/Hismith/max_allowed_hismith_speed"].toInt();
	g_hismith_speed_for_set_initial_pos = data_map["linear_actuator_types/Hismith/hismith_speed_for_set_initial_pos"].toInt();
	g_min_funscript_relative_move = data_map["linear_actuator_types/Hismith/min_funscript_relative_move"].toInt();
	g_dt_for_get_cur_speed = data_map["linear_actuator_types/Hismith/dt_for_get_cur_speed"].toInt();
	g_min_dt_between_speed_changes = data_map["linear_actuator_types/Hismith/min_dt_between_speed_changes"].toInt();
	g_min_dt_start_for_speed_40 = data_map["linear_actuator_types/Hismith/min_dt_start_for_speed_40"].toInt();
	g_speed_change_delay_from_settings_file = data_map["linear_actuator_types/Hismith/speed_change_delay"].toInt();
	g_speed_change_delay = g_speed_change_delay_from_settings_file;
	g_cpu_freezes_timeout = data_map["cpu_freezes_timeout"].toInt();
	g_search_ble_devices_timeout = data_map["search_ble_devices_timeout"].toInt();
	g_funscript_time_shift_ms_default = data_map["funscript_time_shift_ms"].toInt();
	g_funscript_time_shift_ms = g_funscript_time_shift_ms_default;
	g_funscript_time_shift_delta_ms = data_map["funscript_time_shift_delta_ms"].toInt();

	g_hotkey_stop = data_map["hotkey_stop"];
	g_hotkey_pause = data_map["hotkey_pause"];
	g_hotkey_resume = data_map["hotkey_resume"];
	g_hotkey_use_modify_funscript_functions = data_map["hotkey_use_modify_funscript_functions"];
	g_hotkey_funscript_time_shift_up = data_map["hotkey_funscript_time_shift_up"];
	g_hotkey_funscript_time_shift_down = data_map["hotkey_funscript_time_shift_down"];
	g_hotkey_max_device_pos_up = data_map["hotkey_max_device_pos_up"];
	g_hotkey_max_device_pos_down = data_map["hotkey_max_device_pos_down"];
	g_pW->RegisterHotKeys();

	{
		QString str = data_map["B_range"];
		QRegularExpression re_range("\\[(\\d+)-(\\d+)\\]\\[(\\d+)-(\\d+)\\]\\[(\\d+)-(\\d+)\\]");
		QRegularExpressionMatch match;
		match = re_range.match(str);
		if (!match.hasMatch())
		{
			show_msg(QString("ERROR: B_range has wrong format in file: %1").arg(fpath));
			return res;
		}
		g_B_range[0][0] = match.captured(1).toInt();
		g_B_range[0][1] = match.captured(2).toInt();
		g_B_range[1][0] = match.captured(3).toInt();
		g_B_range[1][1] = match.captured(4).toInt();
		g_B_range[2][0] = match.captured(5).toInt();
		g_B_range[2][1] = match.captured(6).toInt();
	}

	{
		QString str = data_map["G_range"];
		QRegularExpression re_range("\\[(\\d+)-(\\d+)\\]\\[(\\d+)-(\\d+)\\]\\[(\\d+)-(\\d+)\\]");
		QRegularExpressionMatch match;
		match = re_range.match(str);
		if (!match.hasMatch())
		{
			show_msg(QString("ERROR: G_range has wrong format in file: %1").arg(fpath));
			return res;
		}
		g_G_range[0][0] = match.captured(1).toInt();
		g_G_range[0][1] = match.captured(2).toInt();
		g_G_range[1][0] = match.captured(3).toInt();
		g_G_range[1][1] = match.captured(4).toInt();
		g_G_range[2][0] = match.captured(5).toInt();
		g_G_range[2][1] = match.captured(6).toInt();
	}

	g_max_telescopic_motor_rocker_arm_proportions = data_map["linear_actuator_types/Hismith/max_telescopic_motor_rocker_arm_proportions"].toDouble();
	g_min_telescopic_motor_rocker_arm_center_x_proportions = data_map["linear_actuator_types/Hismith/min_telescopic_motor_rocker_arm_center_x_proportions"].toDouble();
	g_max_telescopic_motor_rocker_arm_center_x_proportions = data_map["linear_actuator_types/Hismith/max_telescopic_motor_rocker_arm_center_x_proportions"].toDouble();

	g_req_webcam_name = data_map["req_webcam_name"];
	g_webcam_frame_width = data_map["webcam_frame_width"].toInt();
	g_webcam_frame_height = data_map["webcam_frame_height"].toInt();
	g_webcam_fps = data_map["webcam_fps"].toDouble();
	g_webcam_focus = data_map["webcam_focus"].toInt();
	g_webcam_exposure = data_map["webcam_exposure"].toInt();
	g_webcam_end_to_end_latency = data_map["webcam_end_to_end_latency"].toInt();

	g_intiface_central_client_url = data_map["intiface_central_client_url"].toStdString();
	g_intiface_central_client_port = data_map["intiface_central_client_port"].toInt();

	g_linear_actuator_device_name = data_map["linear_actuator_device_name"];

	g_video_player_type = VideoPlayerTypesUtils::from_string(data_map["video_player_type"]);

	g_vlc_url = data_map["video_player_types/VLC/url"];
	g_vlc_port = data_map["video_player_types/VLC/port"].toInt();
	g_vlc_password = data_map["video_player_types/VLC/password"];

	g_rvp_url = data_map["video_player_types/RVP/url"];
	g_rvp_port = data_map["video_player_types/RVP/port"].toInt();

	g_HereSphere_ip_address = data_map["video_player_types/HereSphere/ip_address"];
	g_HereSphere_port = data_map["video_player_types/HereSphere/port"].toInt();

	g_modify_funscript = (data_map["use_modify_funscript_functions"].toInt() == 0) ? false : true;
	g_modify_funscript_function_move_variants = data_map["functions_move_variants"];
	g_modify_funscript_function_move_in_out_variants = data_map["functions_move_in_out_variants"];
	g_functions_move_in_out_variant = data_map["functions_move_in_out_variant"].toInt();

	g_min_search_pos_dif = data_map["linear_actuator_types/Hismith/min_search_pos_dif"].toInt();
	g_max_search_pos_dif = data_map["linear_actuator_types/Hismith/max_search_pos_dif"].toInt();

	g_device_connection_type = data_map["device_connection_type"];
	g_active_linear_actuator_type_index = data_map["active_linear_actuator_type_index"].toInt();

	::ThreadAffinity::g_align_to_p_cores = (data_map["align_to_p_cores"].toInt() == 0) ? false : true;

	//--- FredorchF21S settings ---
	g_max_device_pos.store(data_map["linear_actuator_types/FredorchF21S/max_device_pos"].toInt());
	g_max_segments = data_map["linear_actuator_types/FredorchF21S/max_segments"].toInt();
	g_max_segments_between_plateaus = data_map["linear_actuator_types/FredorchF21S/max_segments_between_plateaus"].toInt();
	g_max_originspeed_diff = data_map["linear_actuator_types/FredorchF21S/max_originspeed_diff"].toDouble();
	g_max_planned_time_deviation = data_map["linear_actuator_types/FredorchF21S/max_planned_time_deviation"].toDouble();
	g_max_planned_time_deviation_with_hold_zones = data_map["linear_actuator_types/FredorchF21S/max_planned_time_deviation_with_hold_zones"].toDouble();
	g_max_result_time_deviation = data_map["linear_actuator_types/FredorchF21S/max_result_time_deviation"].toInt();
	g_add_available_time_on_max_speed_forward_ms = data_map["linear_actuator_types/FredorchF21S/add_available_time_on_max_speed_forward_ms"].toDouble();
	g_add_available_time_on_max_speed_backward_ms = data_map["linear_actuator_types/FredorchF21S/add_available_time_on_max_speed_backward_ms"].toDouble();
	g_min_plateau_planned_ms = data_map["linear_actuator_types/FredorchF21S/min_plateau_planned_ms"].toInt();
	g_min_plateau_result_ms = data_map["linear_actuator_types/FredorchF21S/min_plateau_result_ms"].toInt();
	g_min_move_duration_near_plateau_planned_ms = data_map["linear_actuator_types/FredorchF21S/min_move_duration_near_plateau_planned_ms"].toInt();
	g_min_move_duration_near_plateau_result_ms = data_map["linear_actuator_types/FredorchF21S/min_move_duration_near_plateau_result_ms"].toInt();
	g_min_stroke_duration_planned_ms = data_map["linear_actuator_types/FredorchF21S/min_stroke_duration_planned_ms"].toInt();
	g_min_stroke_duration_result_ms = data_map["linear_actuator_types/FredorchF21S/min_stroke_duration_result_ms"].toInt();
	g_min_time_reserve_for_set_single_slot = data_map["linear_actuator_types/FredorchF21S/min_time_reserve_for_set_single_slot"].toInt();
	g_min_stroke_wait_from_start_ms = data_map["linear_actuator_types/FredorchF21S/min_stroke_wait_from_start_ms"].toInt();
	g_min_segment_duration_forward_ms = data_map["linear_actuator_types/FredorchF21S/min_segment_duration_forward_ms"].toInt();
	g_min_segment_duration_backward_ms = data_map["linear_actuator_types/FredorchF21S/min_segment_duration_backward_ms"].toInt();
	g_max_stroke_delay_until_the_end_ms = data_map["linear_actuator_types/FredorchF21S/max_stroke_delay_until_the_end_ms"].toInt();
	g_min_time_offset_from_expected_time_to_action_start_ms_for_dir_check = data_map["linear_actuator_types/FredorchF21S/min_time_offset_from_expected_time_to_action_start_ms_for_dir_check"].toInt();
	g_max_hold_zone_epsilon = data_map["linear_actuator_types/FredorchF21S/max_hold_zone_epsilon"].toInt();
	g_fredorch_start_delay = data_map["linear_actuator_types/FredorchF21S/fredorch_start_delay"].toInt();
	g_fredorch_get_video_play_run_status_delay = data_map["linear_actuator_types/FredorchF21S/fredorch_get_video_play_run_status_delay"].toInt();
	g_delta_move_end_wait = data_map["linear_actuator_types/FredorchF21S/delta_move_end_wait"].toInt();
	g_max_pos_diff_on_single_move_mm = data_map["linear_actuator_types/FredorchF21S/max_pos_diff_on_single_move_mm"].toDouble();
	g_max_finished_stroke_end_video_time_dif_ms = data_map["linear_actuator_types/FredorchF21S/max_finished_stroke_end_video_time_dif_ms"].toInt();
	dt_final_stroke_wait = data_map["linear_actuator_types/FredorchF21S/final_stroke_wait"].toInt();
	g_max_peak_diff_err = data_map["linear_actuator_types/FredorchF21S/max_peak_diff_err"].toInt();
	g_direction_noise_threshold = data_map["linear_actuator_types/FredorchF21S/direction_noise_threshold"].toDouble();
	g_direction_max_look_back_ms = data_map["linear_actuator_types/FredorchF21S/direction_max_look_back_ms"].toLongLong();
	g_find_turnaround_peak_noise_threshold = data_map["linear_actuator_types/FredorchF21S/find_turnaround_peak_noise_threshold"].toDouble();
	g_find_turnaround_expected_peak_time_max_look_back_ms = data_map["linear_actuator_types/FredorchF21S/find_turnaround_expected_peak_time_max_look_back_ms"].toInt();
	g_stalled_noise_threshold = data_map["linear_actuator_types/FredorchF21S/stalled_noise_threshold"].toDouble();
	g_stalled_max_dtime_ms = data_map["linear_actuator_types/FredorchF21S/stalled_max_dtime_ms"].toInt();
	g_stalled_min_dtime_ms = data_map["linear_actuator_types/FredorchF21S/stalled_min_dtime_ms"].toInt();

	//------------------------------------------------------------------------------------------------

	g_pW->ui->DeviceConnectionTypes->setCurrentText(g_device_connection_type);

	//--- Restore active linear actuator type tab and sync TargetDevices ---
	if (g_active_linear_actuator_type_index >= 0 && g_active_linear_actuator_type_index < g_pW->ui->tabWidgetForDeviceTypes->count())
	{
		g_pW->ui->tabWidgetForDeviceTypes->setCurrentIndex(g_active_linear_actuator_type_index);
		g_pW->ui->TargetDevices->setCurrentIndex(g_active_linear_actuator_type_index);
	}

	g_pW->ui->speedLimit->setText(QString::number(g_max_allowed_hismith_speed));
	g_pW->ui->minRelativeMove->setText(QString::number(g_min_funscript_relative_move));
	g_pW->ui->maxDevicePos->setText(QString::number(g_max_device_pos.load()));
	g_pW->ui->maxSegments->setText(QString::number(g_max_segments));
	g_pW->ui->maxSegmentsBetweenPlateaus->setText(QString::number(g_max_segments_between_plateaus));
	g_pW->ui->minSegmentDurationForwardMs->setText(QString::number(g_min_segment_duration_forward_ms));
	g_pW->ui->minSegmentDurationBackwardMs->setText(QString::number(g_min_segment_duration_backward_ms));

	g_pW->ui->modifyFunscript->setChecked(g_modify_funscript);

	QString tmp_modify_funscript_function_move_variants = g_modify_funscript_function_move_variants;
	QStringList modify_funscript_function_move_variants = g_modify_funscript_function_move_variants.mid(1, g_modify_funscript_function_move_variants.size() - 2).split("],[");
	for (QString& modify_funscript_function_move_variant : modify_funscript_function_move_variants)
	{
		g_pW->ui->functionsMoveVariants->addItem("[" + modify_funscript_function_move_variant + "]");
	}
	g_modify_funscript_function_move_variants = tmp_modify_funscript_function_move_variants;


	QString tmp_modify_funscript_function_move_in_out_variants = g_modify_funscript_function_move_in_out_variants;
	QStringList modify_funscript_function_move_in_out_variants = g_modify_funscript_function_move_in_out_variants.split(";");
	for (QString& modify_funscript_function_move_in_out_variant : modify_funscript_function_move_in_out_variants)
	{
		g_pW->ui->functionsMoveInOutVariants->addItem(modify_funscript_function_move_in_out_variant);
	}
	g_modify_funscript_function_move_in_out_variants = tmp_modify_funscript_function_move_in_out_variants;

	g_pW->ui->functionsMoveInOutVariants->setCurrentIndex(g_functions_move_in_out_variant - 1);

	//--------------------

	g_pW->refreshDevices(false);

	//--------------------

	//--------------------
	{
		g_pW->ui->videoPlayerType->clear();
		for (QString& video_player_type : VideoPlayerTypesUtils::get_types_list())
		{
			g_pW->ui->videoPlayerType->addItem(video_player_type);
		}

		QString video_player_type_str = VideoPlayerTypesUtils::to_string(g_video_player_type);
		int index = g_pW->ui->videoPlayerType->findText(video_player_type_str);

		if (index != -1)
		{
			g_pW->ui->videoPlayerType->setCurrentIndex(index);
		}
		else
		{
			error_msg(QString("ERROR: Failed to find video player type in list: %1").arg(video_player_type_str));
		}
	}
	//--------------------

	res = true;

	return res;
}

void test_vlc()
{
	//-----------------------------------------------------
	// Connecting to VLC player with already opened video

	QNetworkAccessManager test_nma;
	QNetworkRequest test_req;
	{
		QString concatenated = ":" + g_vlc_password; //username:password
		QByteArray data = concatenated.toLocal8Bit().toBase64();
		QString headerData = "Basic " + data;
		test_req.setRawHeader("Authorization", headerData.toLocal8Bit());
		test_req.setTransferTimeout(1000);
	}

	int cur_video_pos = 0, prev_video_pos = 0, video_pos = 0, dt;
	__int64 vlc_sys_time = -1;
	double cur_rate = 1;
	bool is_paused, is_vlc_time_in_milliseconds;
	QString cur_video_filename, prev_video_filename;
	LARGE_INTEGER cur_time;

	show_msg(QString("test_vlc started"));

	while (1)
	{
		prev_video_pos = cur_video_pos;
		make_vlc_status_request(&test_nma, &test_req, is_paused, cur_video_filename, is_vlc_time_in_milliseconds, video_pos, vlc_sys_time, cur_rate);
		{
			VideoPlayerStatus tmp;
			tmp.is_valid = true;
			tmp.is_paused = is_paused;
			tmp.video_pos = video_pos;
			tmp.sys_time = vlc_sys_time;
			tmp.rate = cur_rate;
			tmp.video_filepath = cur_video_filename;
			get_cur_video_pos(tmp, cur_time, cur_video_pos);
		}
		if (cur_video_filename != prev_video_filename)
		{
			prev_video_filename = cur_video_filename;
			prev_video_pos = cur_video_pos;
		}

		if (cur_video_pos < prev_video_pos)
		{
			dt = prev_video_pos - cur_video_pos;
			error_msg(QString("ERROR: cur_video_pos < prev_video_pos, dt: %1").arg(dt));
		}
	}

	show_msg(QString("test_vlc ended"));

	// Stack-local NMA/req destroyed at scope exit.
}

int main(int argc, char *argv[])
{
	// Install the global Qt message handler BEFORE QApplication so
	// every qDebug/qWarning from WinRtBleManager, Buttplug, OpenCV
	// and the rest of the app is captured into execution.log.
	qInstallMessageHandler(log_handler);

	// Start the async log consumer thread (producer-consumer): all qDebug/
	// qWarning disk writes happen there, so a stuck hard drive can never
	// freeze the UI or tracking threads. std::atexit guarantees the queue is
	// flushed and the thread joined on every exit path of main().
	g_logWorkerThread = std::thread(&log_worker_loop);
	std::atexit(log_shutdown);

	//---------------------------------------------------------------
	// Single-instance guard: refuse to start a second MultiDriveFunscriptPlayer in the same
	// user session. Uses a named Win32 mutex (Local\MultiDriveFunscriptPlayer_SingleInstance_v1).
	// The OS releases the kernel handle automatically when the owner process exits,
	// so a legitimate restart after closing the first window always works.
	HANDLE g_singleInstanceMutex = CreateMutexW(nullptr, FALSE, L"Local\\MultiDriveFunscriptPlayer_SingleInstance_v1");
	if ((GetLastError() == ERROR_ALREADY_EXISTS) || (g_singleInstanceMutex == nullptr))
	{
		MessageBoxW(nullptr,
			L"MultiDriveFunscriptPlayer is already running.\nPlease close the existing instance first and try again.",
			L"MultiDriveFunscriptPlayer - single instance guard", MB_ICONERROR | MB_OK);
		if (g_singleInstanceMutex) CloseHandle(g_singleInstanceMutex);
		return 1; // non-zero so scripts / Task Scheduler can flag a failed startup
	}
	// Success path: do NOT CloseHandle() here. The kernel object must stay alive
	// for the whole lifetime of the process; the OS auto-releases the handle at
	// termination, which is exactly when we want the lock to drop.

	std::srand(std::time(nullptr)); // use current time as seed for random generator

	GdiplusStartupInput gdiplusStartupInput;
	ULONG_PTR gdiplusToken;
	GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, NULL);

	QApplication a(argc, argv);
	g_root_dir = a.applicationDirPath();

	// Open the global log file next to the exe. Every
	// qDebug/qWarning from here on out (WinRtBleManager, Buttplug,
	// OpenCV, run_funscript, ...) is appended to
	// <exe directory>\execution.log
	{
		const QString log_path = g_root_dir + "/execution.log";
		g_logFile.setFileName(log_path);
		g_logFileOpen(log_path);
		qDebug().noquote() << QString("Log file ready at: %1").arg(log_path);
	}

	QIcon icon(":/images/icon.ico");
	a.setWindowIcon(icon);

	{
		QFile file(g_root_dir + "\\res_data\\!results_for_get_parsed_funscript_data.txt");
		file.resize(0);
		file.close();
	}

    MainWindow w;
	g_pW = &w;
    w.show();

	// for testing functions:
	{
		// --- Auto-reproducer: F21S loop mode + disconnect (sendRawFrameAndWait always Canceled) ---
		// Connect to F21S, start a looping program, wait 2s, then trigger
		// error_msg (which calls disconnect_from_fredorch -> disconnect ->
		// stopWorker -> sendFrameBlockingWithEcho -> sendRawFrameAndWait).
		// Without the fix, sendRawFrameAndWait ALWAYS returns false because
		// a queued write (keep-alive ping) is still in-flight on the same
		// GATT characteristic and WinRT cancels the blocking write.
		/*{
			if (!get_devices_list(true))
				return 0;
			int cur_idx = g_pW->ui->Devices->currentIndex();
			if (cur_idx < 0)
			{
				error_msg("No BLE device selected. Press 'Refresh Devices' first.");
				return 0;
			}
			uint64_t ble_address = g_pW->ui->Devices->itemData(cur_idx).toULongLong();
			if (!g_pW->connect_to_fredorch(QString::number(ble_address, 16)))
			{
				error_msg("Failed to connect to F21S");
				return 0;
			}

			using FredorchF21sController::FredorchMoveSteps;
			using FredorchF21sController::FREDORCH_EMPTY_SLOT;
			g_pW->fredorch_moveTo(0, {
				{30, 5, 50, 5},
				{30, 5, 0, 5},
				FREDORCH_EMPTY_SLOT,
				FREDORCH_EMPTY_SLOT,
				FREDORCH_EMPTY_SLOT,
				{50, 7, 70, 7},
				{50, 7, 0, 7},
				FREDORCH_EMPTY_SLOT,
				FREDORCH_EMPTY_SLOT,
				FREDORCH_EMPTY_SLOT,
			});
			g_pW->fredorch_LoopOn();
			g_pW->fredorch_Play();

			std::this_thread::sleep_for(std::chrono::milliseconds(2000));
			error_msg("error");
			return 0;
		}*/

		//{
		//	const QString diagPath = "E:\\pr\\Tools\\HismithControl\\source\\tests\\verify.log";
		//	QString diag;
		//	const bool fdOk = get_fredorch_statistics_data(g_fd);
		//	diag += QString("fd_ok=%1 pos_data=%2 spd_data=%3\n")
		//		.arg(fdOk).arg((int)g_fd.positions_data.size()).arg((int)g_fd.speeds_data.size());

		//	fredorch_funscript_data ffd;
		//	QString funscript_path =
		//		R"(...)";
		//	if (get_fredorch_funscript_data(funscript_path, ffd))
		//	{
		//		std::vector<fredorch_splined_data> splined_data;
		//		QString res_details;
		//		bool genOk;

		//		genOk = generate_fredorch_splined_funscript(ffd, 9486, 1533875, 0, 9490, g_fd, g_max_device_pos, 1, g_max_segments, g_max_segments_between_plateaus,
		//			g_min_move_duration_near_plateau_planned_ms, g_min_plateau_planned_ms, g_min_stroke_duration_planned_ms,
		//			g_max_hold_zone_epsilon, g_min_segment_duration_forward_ms, g_min_segment_duration_backward_ms, splined_data, &res_details);

		//		//genOk = generate_fredorch_splined_funscript(ffd,
		//		//	0, ffd.funscript_data[0].first, -1, ffd.funscript_data.size() - 1,
		//		//	g_fd,
		//		//	g_max_device_pos, 0, g_max_segments, g_max_segments_between_plateaus, g_min_move_duration_near_plateau_planned_ms, g_min_plateau_planned_ms, g_min_stroke_duration_planned_ms, g_max_hold_zone_epsilon, g_min_segment_duration_forward_ms, g_min_segment_duration_backward_ms, splined_data, &res_details);

		//		/*std::vector<fredorch_splined_data> result;
		//		for (int id = 0; id < static_cast<int>(ffd.strokes_info.size()); ++id) {
		//			genOk = generate_fredorch_splined_funscript(ffd, ffd.strokes_info[id].stroke_begin_id,
		//				ffd.funscript_data[ffd.strokes_info[id].stroke_begin_id].first, result.size() > 0 ? result.back().device_pos : - 1,
		//				ffd.strokes_info[id].stroke_end_id,
		//				g_fd, g_max_device_pos, 1, g_max_segments, g_max_segments_between_plateaus,
		//				g_min_move_duration_near_plateau_planned_ms, g_min_plateau_planned_ms, g_min_stroke_duration_planned_ms,
		//				g_max_hold_zone_epsilon, g_min_segment_duration_forward_ms, g_min_segment_duration_backward_ms, result);
		//			if (!genOk)
		//			{
		//				break;
		//			}
		//			splined_data.append_range(result);
		//		}*/

		//		diag += QString("gen_ok=%1 splined_rows=%2\n---- details ----\n%3---- end details ----\n")
		//			.arg((int)genOk).arg((int)splined_data.size()).arg(res_details);
		//		if (genOk)
		//		{
		//			save_splined_funscript("E:\\pr\\Tools\\HismithControl\\source\\tests\\test5.splined.funscript", splined_data,
		//				ffd.funscript_data[0].first,
		//				FredorchSplinePlanner::devPosForSecond(g_fd.positions_data, ffd.funscript_data[0].second, g_max_device_pos),
		//				g_fd);
		//			save_splined_data_csv("E:\\pr\\Tools\\HismithControl\\source\\tests\\test5.splined_data.csv", splined_data);
		//		}
		//	}
		//	else
		//	{
		//		diag += "funscript_parse_failed\n";
		//	}

		//	QFile df(diagPath);
		//	if (df.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
		//	{
		//	 QTextStream ts(&df);
		//	 ts << diag;
		//	 df.close();
		//	}
		//	qInfo().noquote() << "VERIFY LOG START" << diag << "VERIFY LOG END";

		//	//return 0;
		//}

		//get_statistics_with_hismith();

		//get_performance_with_hismith(5);

		//test_camera();

		//test_err_frame(g_root_dir + "\\error_data\\2025.01.14_22.47.31_frame_orig.bmp");
		//test_err_frame(g_root_dir + "\\error_data\\2025.08.05_18.14.09_frame_orig.bmp");
		//test_err_frame(g_root_dir + "\\error_data\\2026.04.15_19.42.19_frame_orig.bmp");

		//show_msg(QString("test message"), 5000, true, false, 0.1);
		//show_msg(QString("123"));
		//show_msg(QString("567"));
		//show_msg("", 0, MessageType::Clean);

		//test_hismith(5);

		//cv::destroyAllWindows();

		//test_vlc();

		//return 0;
	}

	if (!LoadSettings())
	{
		return 0;
	}

	// ---------------------------------------------------------------------
	// T1 — Dump the system topology NOW (after log-file is open), so the
	// line is captured in execution.log and the user can verify, before any
	// pin call happens, what the OS reports for this machine:
	//   - total logical-processor count (hardware_concurrency)
	//   - active-processor mask
	//   - resolved P-core count & master-switch state
	// ---------------------------------------------------------------------
	qDebug().noquote() << ::ThreadAffinity::dumpTopology();
	qDebug().noquote() << "[ThreadAffinity] Topology above. "
		<< (::ThreadAffinity::g_align_to_p_cores.load() ? "PINNING ENABLED" : "PINNING DISABLED") << ".";

	// ---------------------------------------------------------------------
	// T3 — pin the UI (main) thread to P-core #0.
	//
	// On hybrid CPUs (Intel 12th-14th Gen, AMD Strix) this is the single most
	// impactful pin: WinRT Completed delegates (i.e. the BLE write ack for
	// "Direct Bluetooth LE (WinRT)") fire through PostMessage into THIS
	// thread's message queue, so the UI thread's core placement directly
	// determines the observed 50 fps vs 60 fps on the winrt transport.
	// Buttplug is a plain TCP socket and is insensitive to this, which is
	// why Intiface Central looks stable.
	//
	// Core allocation (matches ThreadAffinity.h contract):
	//   idx 0 : UI thread (here)
	//   idx 1 : worker (run_funscript / test_hismith / get_performance /
	//           get_statistics)      — see mainwindow.cpp
	//   idx 2 : ThreadedCapture      — see ThreadedCapture::capture_loop
	//   idx 3 : ThreadedPlayer       — see ThreadedPlayerStatus::status_loop
	//
	// No-op when g_align_to_p_cores is false OR when the system has fewer
	// than one usable P-core slot (impossible on x64, but the check covers
	// 32-bit and exotic topologies).
	// ---------------------------------------------------------------------
	if (::ThreadAffinity::resolvedPCoreCount() >= 1)
	{
		::ThreadAffinity::pinCurrentThread(/*idx=*/0, ::ThreadAffinity::kTagUiWorkerMain);
		qDebug().noquote() << "[ThreadAffinity] UI thread pinning completed.";
	}
	else
	{
		qInfo().noquote() << "[ThreadAffinity] UI thread pinning SKIPPED — "
			<< "g_align_to_p_cores=false or no P-core slots available. "
			<< "Windows scheduler will place the UI thread as it wishes.";
	}

    return a.exec();
}
