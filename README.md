# MultiDriveFunscriptPlayer *(formerly HismithControl)*

## About Project
**MultiDriveFunscriptPlayer** is a high-precision linear actuator controller and `.funscript` player (supporting **Hismith**, **Fredorch F21S / YXlinksSPP**, and similar devices) designed to accurately reproduce scripted movements—not just average speed, but exact stroke shapes, intermediate velocities, and phase timing—in real-time synchronization with video players.

Once configured, you simply press **Start**: the application automatically detects the active video in your player, loads the matching `.funscript` file, and synchronizes actuator movements with the scene.

To be able to do this it uses computer vision with your webcam which tracks the actuator rotation (angle position at each moment) and tries by manipulation with speed changes to achieve all required movements.

For this moment it has very good results when speed is not too high, especially in slow movements (it can track very good all changes). In case of high speed 3-4+ strokes per second it also has not so bad results.

For minimize complexity of used computer vision algorithms, also as for increase accuracy and speed for making decision, it uses color markers which you will need to place on the device (more details below).

### Supported Drives & Control Modes
Both supported drives use **real-time closed-loop computer vision** (webcam tracking) to achieve high phase accuracy and dynamic trajectory correction during playback:
1. **Hismith (Webcam Rotation Tracking + BLE / Intiface):**
   - Tracks blue and green color markers to measure real-time crank rotation angle and dynamically adjusts motor speed to follow complex stroke curves.
   - Supports Direct Bluetooth LE (WinRT) and Intiface® Central (Buttplug.io).
2. **Fredorch F21S (`YXlinksSPP`) (Webcam Rod Tracking + Direct BLE Program Mode):**
   - Communicates directly over Bluetooth LE (Modbus RTU over GATT) using multi-step program slots.
   - **Requires a webcam with three blue markers in runtime:** continuously tracks real rod position to dynamically recalculate splines, apply latency/inertia compensation, and correct open-loop step drift on the fly.
   - *(Note: On extreme prolonged runs without mechanical load, pausing playback disconnects the BLE link so you can power-cycle the unit to restore hardware homing if needed; resuming automatically reconnects).*

---

## Forum
Discussion forum on: [discuss.eroscripts.com](https://discuss.eroscripts.com/t/hismithcontrol-hismith-control-with-funscripts-support/169661)

## Key Features
- **Multi-Drive Support:** Native support for **Hismith** and **Fredorch F21S / YXlinksSPP** linear drives.
- **Direct WinRT Bluetooth LE:** Low-latency native Windows BLE transport with automatic bridge wake-up and echo verification.
- **Dynamic Stroke Length & Time Shift:** Adjust maximum stroke length (`Shift+Y` / `Shift+U`) and timing offset (`Shift+T` / `Shift+G`) on the fly during playback via hotkeys.
- **Modify Funscript Functions:** Automatically enriches simple up/down strokes with customizable sub-stroke velocity profiles (`[fast:slow:fast]`, `[slow:fast:slow]`, etc.).
- **Video Speed Rate Sync:** Automatically detects playback speed changes (slow-down / speed-up) in supported video players in real time.
- **Safety Script Pre-Check (`Check Funscript`):** Analyzes and smooths unsafe high-frequency vibrations or micro-strokes tailored to the selected target device (`Hismith` or `Fredorch F21S`).

## What Is Required
- You will need:
	- **Supported Drive:**
		- **Hismith** with remote control support (or possibly any other similar machine), **OR**
		- **Fredorch F21S / YXlinksSPP** (BLE).
	- **PC:** Windows 10 / Windows 11 (tested on Windows 11 Pro).
	- **Web Camera (Required in runtime for both Hismith and Fredorch F21S):**
		- **1080p @ 60fps Webcam** with manual focus (e.g., `300`), manual exposure (`-6` or lower), and `"webcam_end_to_end_latency"` set to `~50` ms (gives the best tracking and spline recalculation accuracy).
		- **Smartphone via USB** (`720p @ 30fps`, manual focus/white balance, flashlight on, e.g. via *Camo Studio*, `"webcam_end_to_end_latency"` set to `~120` ms).
		- **External Backlight:** A dim Ring Light placed around the webcam improves marker detection and allows low exposure settings.
	- **Color Markers (Required):** Removable electrical tape placed on the moving/reference parts of the mechanism (blue & green for Hismith; three blue markers for Fredorch F21S).
	- **Remote / Gamepad (Recommended):** Xbox Wireless Controller or similar mapped to keyboard hotkeys via [JoyToKey](https://joytokey.net/en/).

---

## Common Setup (Video Players & Script Pre-Check)

1. **Configure a Supported Video Player:**
   - **VLC Special Build (Recommended):** Provides millisecond-accurate sync. Download from [3rdParty VLC fork releases](https://code.videolan.org/skosnits/vlc-extended-playlist-support/-/releases). Enable HTTP interface (see [OSR Wiki guide](https://osr.wiki/books/funscript-playback/page/play-funscripts-using-vlc-and-multifunplayer)) and match `settings.xml`:
     ```xml
     <VLC>
     	<url>http://127.0.0.1</url>
     	<port>8080</port>
     	<password>1234</password>
     </VLC>
     ```
     Verify by opening `http://127.0.0.1:8080/requests/status.xml` in your browser (it will ask for user and password — in my case empty username and password `1234`, after providing it will show VLC statistics data).
   - **Random Video Player:** Enable *Start timecode server* in `Settings -> Sync` (verify at `http://127.0.0.1:13579/variables.html`).
   - **HereSphere (VR):** Enable *Timestamp Server* in `User Settings -> Timestamp Server` (`Update Interval: 0.1`), matching `settings.xml`:
     ```xml
     <HereSphere>
     	<ip_address>127.0.0.1</ip_address>
     	<port>23554</port>
     </HereSphere>
     ```
   - **Standard VLC *(Not Recommended)*:** Sync lag may reach `500–1000` ms.

2. **Pre-Check Your Funscript (`Check Funscript`):**
   - In the **Check Funscript** section, select **Target device** (`Hismith` or `Fredorch F21S`) so the checker uses the proper physical limits and movement logic for your hardware.
   - **Tip for Fredorch F21S:** Before running **Check Funscript**, temporarily set **Max Device Pos** to your device's maximum (`150` for standard F21S, `200` for Pro) to inspect all potential speed/stroke bottlenecks across the full range.
   - Click **Check Funscript** and select a `.funscript` or video file. The tool will highlight any problematic segments and save the processed script and report to `res_data\!results_for_get_parsed_funscript_data.txt`.

---

## Setup & Calibration for Fredorch F21S (`YXlinksSPP`)

### 1. Apply Three Blue Markers (`B_range`) at Zero (Home) Position
Because the webcam continuously tracks real rod position during playback to recalculate splines and compensate for drift, proper marker placement is required:
1. Power on the device and ensure it is resting at its restored **zero (home) position** before placing any tape.
2. **Place Color Markers** on your Fredorch F21S as shown in the [example_images/fredorch_f21s](https://github.com/samsmit362/MultiDriveFunscriptPlayer/tree/master/example_images/fredorch_f21s):
   - **Marker 1 (Fixed Reference on Body):** Place a vertical strip of blue tape (~`2 cm` wide, 1 tape width) right at the front edge of the main housing body. All distances below are measured from this reference edge.
   - **Marker 2 (Moving Rod — First Mark at `5 cm`):** Place a wider blue marker (~`2.5 cm` wide, e.g. `1.5` tape widths overlapped) on the moving rod so that its **right edge** is positioned at **exactly `5 cm`** from the housing reference edge.
   - **Marker 3 (Moving Rod — Second Mark at `10 cm`):** Place a second wider blue marker (~`2.5 cm` wide) further along the moving rod so that its **right edge** is positioned at **exactly `10 cm`** from the housing reference edge (`5 cm` after the first rod marker's right edge).
   - *(Tip: Making the two rod markers wider ~`2.5 cm` significantly improves sub-pixel detection stability during fast motion).*

### 2. Connection, Camera Setup & Optional Statistics Calibration

> **Note:** Default calibration tables (`positions_data` / `speeds_data`) for the standard Fredorch F21S are already built in, so you can run scripts right away without running any statistics. The steps below are required for webcam setup and marker verification; **Get Fredorch Statistics** is only needed if you own the **Pro** version (up to `200` device pos) or want to build custom speed/position lookup tables for your specific unit.

1. Switch to the **Fredorch F21S** tab in the GUI, select your webcam, and select your BLE device in **Common Settings** (`Device Connection Type: Direct Bluetooth LE (WinRT)` — Fredorch F21S appears in the Bluetooth device list as **`Fredorch F21S (YXlinksSPP)`**).
2. **Configure Webcam (`Test Webcam`):**
   - Click **Test Webcam**, set manual focus and exposure (`-6` or lower), and verify that all three blue markers are cleanly highlighted without background interference.
   - Press **Enter** to confirm and save settings (`Ctrl+S`).
3. **Measure Webcam Latency (`Get Webcam End-to-End Latency`):**
   - Point the camera at your monitor and run the latency test to set `"webcam_end_to_end_latency"` in `settings.xml`.
4. **Verify Tracking & BLE Link:**
   - Use **Test Webcam+Fredorch F21S** to verify real-time rod position tracking in motion.
   - *(Optional)* Run **Get Fredorch Statistics** (`Start Speed: 0`, `End Speed: 14` or up to `20` on Pro, `Max Pos: 150` or `200` on Pro) if you own the Pro version or want to build custom speed/position lookup tables for your specific unit (built-in tables for standard F21S are already included by default).
5. Adjust **Fredorch F21S Settings**:
   - **Max Device Pos `[10-150, on Pro up to 200]`:** Maximum stroke position limit (device supports only discrete positions in multiples of `10`; can also be adjusted live during playback via hotkeys `Shift+Y` / `Shift+U`).
   - *(Experimental / advanced options — default values work best for most cases, adjust only for experiments):*
     - **Max Segments Per Stroke `[1-10]`:** Maximum number of multi-speed segments used to approximate a single stroke curve (default `4`). *Note: Unlike Hismith's smooth crank mechanism, Fredorch naturally produces some baseline mechanical vibration; setting higher segment counts (8–10) triggers rapid step-like speed switching that amplifies motor "singing" and heavy high-frequency vibration—which can numb tactile sensitivity and mask the actual stroke shape rather than improving smoothness.*
     - **Max Segments Between Plateaus:** Segment limit for transitions between flat/hold sections (default `2`).
     - **Min Segment Duration In Forward / Backward Direction (ms):** Target minimum duration per segment (`80` ms / `100` ms by default) that the spline planner will aim for to respect BLE/UART timing limits. In case of very fast movements, the planner will dynamically reduce it down to `50` ms as a hard floor.
6. Press **Start** and play your video.

---

## Setup & Calibration for Hismith (Webcam Tracking)

1. **Place Color Markers** on your Hismith as shown in the [example_images/hismith](https://github.com/samsmit362/MultiDriveFunscriptPlayer/tree/master/example_images/hismith) folder:
   - **`B_range` (Blue):** Left corner edge of Hismith (left border must always remain fully visible, if it is not — try to change webcam position, if it doesn't help try to extend it by something which will be detected as set related to it color), center of rotation (for detect its placement), and right joint of the telescopic motor rocker arm.
   - **`G_range` (Green):** Rotating part of the telescopic motor rocker arm (any overlap between Blue and Green highlights in Red and is treated as related to Green).
   - **Intersected color ranges** of `B_range` with `G_range` will be highlighted as Red and treated as related to Green.
2. **Select Connection Type:**
   - **Direct Bluetooth LE (WinRT)** *(Recommended — lowest latency)*, or
   - **Intiface® Central** ([download](https://intiface.com/central/)).
3. **Configure Webcam (`Test Webcam`):**
   - Select your camera and click **Test Webcam**.
   - **<font color="red">Set manual focus (e.g., `300`) and manual exposure (`-6` or lower)</font>** via hotkeys or `settings.xml` to minimize latency.
   - Press **Enter** to confirm marker ranges and **File -> Save Settings (`Ctrl+S`)**.
4. **Measure Webcam Latency (`Get Webcam End-to-End Latency`):**
   - Point the camera at your monitor and run the latency test to set `"webcam_end_to_end_latency"` in `settings.xml`:
     - Webcam 1080p 60fps in good case: `50–80` ms (in low light conditions, due to auto exposure, it increases to `100–120` ms — very bad case).
     - USB Smartphone (720p @ 30fps): `120–160` ms.
     - Wi-Fi Smartphone: `200–350+` ms.
   - The next statistic was obtained by tests:
     - Webcam 1920x1080 60fps "webcam_end_to_end_latency" set to 50:
       - average_dif_end_pos: 3-9, deviation_dif_end_pos: 16-22
     - Smartphone 1280x720 30fps (for decrease End-to-End Latency) "webcam_end_to_end_latency" set to 120:
       - average_dif_end_pos: 3-12, deviation_dif_end_pos: 19-25
5. **Calibrate Drive (`Test Webcam+Hismith` & `Get Hismith Statistics Data`):**
   - Run **Test Webcam+Hismith** to verify angle tracking at low speed (`5`). By default it will start Hismith on mostly very low speed 5, which you can change to any other for check how good it can track all without errors. After 10 seconds it will show in top average speed value.
   - Run **Get Hismith Statistics Data** (~20 min, generates `data\speed_statistics_data_[speed].txt` across speeds `1–100`) for optimal accuracy on your specific setup. In this case it will automatically run Hismith in range "Start Speed"-"End Speed" (by default: 1-100) for about 3+7 seconds on each speed. You can set at which range regenerate data and stop at any time.
   - You can also run **Test Performance** — in my case avg_dt_* results are ~42 (milliseconds), max_dt_* ~67-93 and it is enough for get good results. The lower values the more accurate and often the application can control the device.
6. **Start Playback:**
   - Press **Start**. The program will be minimized to tray, but it will notify users about its status by popup messages shown topmost on the middle of screen — they will not break your current mouse focus, so you can play video in fullscreen without issues with hotkeys etc.
   - If video player is not found it will show a message that it's waiting for it.
   - When you select or open a video file (in playlist) which has a funscript located near the video file with the same base name, it will show "Ready to go" or "Running" depending on whether video is on pause or not.
   - **See available hotkeys and actions in the tray menu where the app will be hidden.**
7. **Check Results:**
   - After playback, inspect `res_data\!results_[date].txt`. Look at `dif_end_pos` (angular error in degrees out of `360°`; `-` means late arrival, `+` means early arrival; values within `-45` to `+45` indicate good tracking):
     ```
     dif_end_pos:-19 start_t:0:07:50:424 len:280 req_dpos:180+(52) ...
     dif_end_pos:-15 start_t:0:07:50:704 len:400 req_dpos:180+(114) ...
     dif_end_pos:-6  start_t:0:07:51:104 len:360 req_dpos:180+(87) ...
     dif_end_pos:4   start_t:0:07:51:464 len:360 req_dpos:180+(94) ...
     dif_end_pos:-12 start_t:0:07:51:824 len:238 req_dpos:180+(55) ...
     dif_end_pos:0   start_t:0:07:52:062 len:320 req_dpos:180+(137) ...
     ...
     average_dif_end_pos: 3 deviation_dif_end_pos: 16
     ```

---

## <font color="red">! SAFETY WARNING !</font>
- **<font color="red">Always keep the physical power button or emergency stop hotkey within reach.</font>**
- Funscripts often contain extreme stroke speeds or high-frequency vibration patterns that exceed mechanical limits or can cause injury. Always inspect new scripts in [OpenFunscripter](https://github.com/OpenFunscripter/OFS) or run **Check Funscript** before use.
- **Speed & Stroke Limits:** By default, speed limits are capped (e.g., `50%` on Hismith) for safety. Only raise limits to `100%` after verifying the scene.
- **Video Seeking:** Always pause playback (`Pause Run` hotkey) before scrubbing/jumping along the video timeline to prevent sudden high-speed jumps.
- Due to different reasons like computer freeze or "Intiface® Central" lose device connection, be aware to stop the device by power button or hotkeys. If you are not sure about a script or fear to get injury you can limit max speed in program by changing "Hismith Speed Limit" in GUI, also recommend to minimize stroke length in this case.
- **For max good experience but wholly on your risk it is recommended to set "Hismith Speed Limit" to 100 (100%)** and try to use with turned "off" and "on" (both variants) "Use Modify Funscript Functions" CheckBox but don't forget to check each scene before usage.

---

## Device Connection Types
- Program now supports two types of Device Connection Types:
	- **Direct Bluetooth LE (WinRT)** — should work faster with less end-to-end latency.
	- **Intiface® Central (Buttplug.io)** — supports more devices (https://intiface.com/central/).

---

## Configuration Reference (`settings.xml`)

### Dynamic Max Device Pos Hotkeys (Fredorch F21S)

Dynamically increase or decrease the maximum allowed device stroke position (`Max Device Pos`) in real time during script execution. Device supports only discrete positions in multiples of `10` (hardcoded step), valid range `10–150` (up to `200` on Pro):

```xml
<hotkey_max_device_pos_up>Shift+Y</hotkey_max_device_pos_up>
<hotkey_max_device_pos_down>Shift+U</hotkey_max_device_pos_down>
```

### Funscript Time Shift (Real-Time Sync Offset)

Adjusts script execution timing relative to video playback in milliseconds via hotkeys:

```xml
<funscript_time_shift_ms>-30</funscript_time_shift_ms>
<funscript_time_shift_delta_ms>10</funscript_time_shift_delta_ms>
<hotkey_funscript_time_shift_up>Shift+T</hotkey_funscript_time_shift_up>
<hotkey_funscript_time_shift_down>Shift+G</hotkey_funscript_time_shift_down>
```

### Align Threads to P-Cores

Pins capture and BLE worker threads to performance CPU cores (1 = enabled by default, 0 = disabled):

```xml
<align_to_p_cores>1</align_to_p_cores>
```

### Align Position at Action Start (Hismith)

The **search_pos_dif** parameter represents the allowed angular difference (in degrees out of `360°`) between target and actual position when starting the first action:

```xml
<min_search_pos_dif>-10</min_search_pos_dif>
<max_search_pos_dif>70</max_search_pos_dif>
```

### Min Funscript Relative Move

**It is used for modify funscript actions to increase safety in cases of very fast stroking or vibration simulations on scenes where they are totally missed or not.**

If move change from up to down (or vice versa) according to funscript is lower than "Min Funscript Relative Move" it will try to find the first next move with which min to max positions will be >= "Min Funscript Relative Move". If such is found it will combine from min to max all actions with averaging values to single move (with trying to save internal move details).

For more details which actions were averaged you can see in `res_data\!results_for_get_parsed_funscript_data.txt`. You can get list of modified actions by using **"Check Funscript" button** by providing path to funscript or video file to which it is related. Program saves result parsed funscript to `res_data` folder with same name as original file used.

- Higher value = safer, smoother motion.
- Lower value = closer to raw script, higher mechanical load.
- **Recommended: 20–30**, but check which moves were changed by "Check Funscript" button.

### Modify Funscript Functions

You can use this option for get better experience on simple moves.

In most cases funscripts use simple patterns for "in" (going inside) and "out" (going outside) moves without details how to make it (without additional points inside such moves). In case of turn on this feature ("Use Modify Funscript Functions" CheckBox) it will automatically replace such simple moves by adding additional move detail points inside moves.

**You can turn on/off or switch used Modify Funscript Functions even during execution by using hotkey (`<hotkey_use_modify_funscript_functions>` in settings.xml).**

Variants of such added points are defined in "Functions move variants:" GUI (`<functions_move_variants>` in settings.xml).

Its format is:
```
[ddt(0.0-1.0):ddpos[0.0-1.0]|ddt(0.0-1.0):ddpos[0.0-1.0]|...],[ddt(0.0-1.0):ddpos[0.0-1.0]|ddt(0.0-1.0):ddpos[0.0-1.0]|...],...
```
or
```
[unchanged],...
```
where:
- **ddt** is relative time offset in percents from "move start time" to "move end time" and whose value should be in range (0.0, 1.0)
- **ddpos** is relative move offset in percents from "move start position" to "move end position" and whose value should be in range [0.0, 1.0]
- **unchanged** is used in case of random move generation and allows to randomly skip changes for some moves.

For example:
```xml
<functions_move_variants>[unchanged],[0.25:0.38|0.75:0.62],[0.25:0.12|0.75:0.87]</functions_move_variants>
```
Define three move variants:
- First variant (id == 1): `[unchanged]` — use move variant without changes
- Second variant (id == 2): `[0.25:0.38|0.75:0.62]` — which by adding two inside points defines move details pattern like: **[fast:slow:fast]**
- Third variant (id == 3): `[0.25:0.12|0.75:0.87]` — which by adding two inside points defines move details pattern like: **[slow:fast:slow]**

For define which variant to use for concrete move types "in" (going inside) or "out" (going outside) are used "Functions move in/out variants:" in GUI (selected sub variant in ComboBox will be used), `<functions_move_in_out_variants>` and `<functions_move_in_out_variant>` (which contains selected sub variant ID) in settings.xml.

Its format is:
```
[min_speed_in_rpm_1-max_speed_in_rpm_1:move_in_variant_id_1_1/move_out_variant_id_1_1|(or)move_in_variant_id_1_2/move_out_variant_id_1_2|...],
[min_speed_in_rpm_2-max_speed_in_rpm_2:move_in_variant_id_2_1/move_out_variant_id_2_1|(or)move_in_variant_id_2_2/move_out_variant_id_2_2|...],...;
[min_speed_in_rpm_1-max_speed_in_rpm_1:move_in_variant_id_1_1/move_out_variant_id_1_1|(or)move_in_variant_id_1_2/move_out_variant_id_1_2|...],
[min_speed_in_rpm_2-max_speed_in_rpm_2:move_in_variant_id_2_1/move_out_variant_id_2_1|(or)move_in_variant_id_2_2/move_out_variant_id_2_2|...],...
```
If simple move has average speed in rpm in range `[min_speed_in_rpm_"id", max_speed_in_rpm_"id"]` then random "in/out" move variant pair will be used from `[move_in_variant_id_"id"_1/move_out_variant_id_"id"_1|(or)move_in_variant_id_"id"_2/move_out_variant_id_"id"_2|...]`.

where:
- **speed in rpm** — is number of strokes per minute
- **min_speed_in_rpm_"id"** should be >= 0
- **max_speed_in_rpm_"id"** should be > 0 and can be set to "maximum"
- **move_(in or out)_variant_id_"id"_"sub_id"** should take value from 1 to "number_of_move_variants_in_<functions_move_variants>" or set to "random"

For example:
```xml
<functions_move_in_out_variants>[0-200:2/3|3/2|random/random],[200-maximum:1/2];[0-200:3/2]</functions_move_in_out_variants>
<functions_move_in_out_variant>1</functions_move_in_out_variant>
```

- If simple move type is "in" and its average speed in rpm > 0 and <= 200 (in range [0, 200]) then additional detail points will be added from move variant with id == 2 (according pair: 2/3) or id == 3 (according pair: 3/2) or random id (according pair: random/random) randomly.
- If simple move type is "in" and its average speed in rpm >= 200 and <= maximum (in range [200, maximum]) then additional detail points will be added from move variant with id == 1 (according pair: 1/2).
- If simple move type is "out" and its average speed in rpm > 0 and <= 200 (in range [0, 200]) then:
	- if previous was simple move "in" with average speed in range [0, 200] and was selected move variant from pair '2/3' then additional detail points will be added from move variant with id == 3 (according pair: 2/3)
	- if previous was simple move "in" with average speed in range [0, 200] and was selected move variant from pair '3/2' then additional detail points will be added from move variant with id == 2 (according pair: 3/2)
	- if previous was simple move "in" with average speed in range [0, 200] and was selected move variant from pair 'random/random' then additional detail points will be added from move variant with random id (according pair: random/random)
	- if previous move was not "simple move 'in' with average speed in range [0, 200]" then additional detail points will be added from move variant with id == 3 (according pair: 2/3) or id == 2 (according pair: 3/2) or 'random' (according pair: random/random) randomly.
- If simple move type is "out" and its average speed in rpm >= 200 and <= maximum (in range [200, maximum]) then additional detail points will be added from move variant with id == 2 (according pair: 1/2).

### Video Speed Rate Changes

This program also supports video speed rate changes, so you can assign hotkeys for slow down or increase video speed in video player, and this application will automatically detect it in real time.

---

## Known Issues

- **Intiface® Central Disconnects:** Sometimes "Intiface® Central" loses the Hismith device; in such case the device continues to run on the last set speed. Be ready to stop its moves by using its original wired controller.
- **Intiface® Central Unpredictable Behavior:** Sometimes (in rare cases) after pressing "Start" it does unpredictable moves, freezes, or increases speed (looks like something freezes communication with "Intiface® Central" — antivirus, system update, etc. — or its internal issue). To avoid such situations, after each initial "Start" check how Run is going with video navigation etc., and only if all is going well use it. Otherwise, reboot OS resolves the issue.
- **Device Not Found After "Start":** Sometimes even when Hismith device is found on "Test Webcam+Hismith", after pressing "Start" it still shows an issue that it can't find the device. Known solution is to reboot OS.
- **Hismith Stopping Inertia:** The most complex case in automatic Hismith device control is to stop its rotation. According to experiments, there is a time delay ~150 milliseconds between setting speed change and real device speed changes appearance. Also, if device is running on high speed, it can take about a half of second for full stop even when speed is set to 0. In these cases **dif_end_pos** can be > 90 and sometimes > 180.
- **Fredorch F21S Zero Drift:** During prolonged high-speed operation without mechanical load, internal step position can gradually drift. Pausing playback disconnects the BLE link so you can power-cycle the unit to re-home; resuming automatically reconnects.
- **Fredorch F21S Extreme Speeds:** On maximum stroke lengths at top speed where mechanical velocity cannot keep up with the script, extreme segments are trimmed/clamped, and rare controller dropouts automatically trigger playback pause for safe recovery.

---

## This project uses next 3rdParty projects:
- [buttplugCpp](https://github.com/dumbowumbo/buttplugCpp)
- [OpenCVDeviceEnumerator](https://github.com/studiosi/OpenCVDeviceEnumerator)
