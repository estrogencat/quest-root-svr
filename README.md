# Quest Root Tools for SteamVR

SteamVR add-ons for **rooted** Meta Quest headsets, for when you play through **Virtual Desktop**.

They show up in SteamVR's settings as **Quest Root Tools**.

> [!WARNING]
> These need a rooted headset. If yours isn't rooted, they won't do anything. Your headset won't be harmed, but the add-on's status will just say it needs root access.

## What it does

Turn your Quest's screen down further than it normally allows, right from SteamVR.

Even at its lowest brightness setting, the Quest 2's screen is still pretty bright, especially in a dark room. That's because the Quest only lets you use a small part of what the backlight can do. Dimming the picture with an overlay doesn't really help, since the backlight stays just as bright behind it.

This add-on dims the actual backlight, all the way down to 1% of full brightness. You control it with the **Display Brightness** slider SteamVR already has (the one Valve Index owners get), in SteamVR's video settings and in Quick Settings in VR.

- Changes fade smoothly instead of jumping, so they're easier on your eyes.
- The slider is spaced so every step looks like about the same change.
- It stays dim when your refresh rate changes, like when Virtual Desktop switches between desktop mode and VR mode.
- It can set your headset back to normal brightness when you close SteamVR, so the Quest's own menus aren't dim.
- It can turn the screen off while you're not wearing the headset, and tell SteamVR and your games when you take it off, like an Index does. This works even if you've turned off the Quest's own sleep-when-removed setting.
- It can run the headset's fan faster than the Quest normally lets it go while SteamVR is open, and turn that on by itself when the headset gets hot.
- It shows how hot your headset is, and whether it's slowing itself down to cool off.
- It sets SteamVR's play area to your Quest's Guardian, so you only draw it once.
- It can turn on your Quest's Night display (a warmer picture) from SteamVR.
- It can show your surroundings in SteamVR's Room View, using all four of the headset's cameras, like the Quest's own passthrough. See [Camera Passthrough](#camera-passthrough).
- It can let you use hand tracking on one hand while holding a controller in the other, and show hands instead of controllers for Virtual Desktop's tracked hands. See [Hand Tracking](#hand-tracking).

Nothing is changed permanently. If you restart your headset, it goes back to normal brightness.

## What you'll need

- A **rooted** Meta Quest 2 with **developer mode** turned on
- Root access allowed for **Shell** (that's what ADB uses) in your root manager, like Magisk
- **ADB** on your PC (it's free, the guide below shows you how to get it)
- SteamVR and Virtual Desktop on Windows

It's been tested on a Quest 2 running Horizon OS v2.5 (Android 14). Other headsets or versions might work, but they haven't been tried. If yours doesn't, the add-on's status will say so instead of guessing.

## Installing

1. Download the latest zip from the [Releases page](https://github.com/estrogencat/quest-root-svr/releases).
2. Extract it somewhere it can stay, like `C:\SteamVR Add-ons\quest-root-svr`. SteamVR loads it from that folder, so don't delete or move it later.
3. Double-click `install.cmd`.
4. Restart SteamVR.

Then follow the setup guide below to connect your headset.

## Setting up wireless ADB

You only need to do most of this once.

### 1. Turn on developer mode

1. Open the **Meta Horizon** app on your phone.
2. Go to **Menu → Devices**, select your headset, then **Headset settings → Developer mode**, and turn it on.
3. Restart your headset.

You've probably done this already if your headset is rooted.

### 2. Get ADB

1. Download **SDK Platform-Tools for Windows** from [Google's Android site](https://developer.android.com/tools/releases/platform-tools).
2. Extract the zip so you end up with `C:\platform-tools\adb.exe`.

The add-on will find ADB there by itself. It also finds the copy that comes with SideQuest or Meta Quest Developer Hub, if you have one of those installed.

### 3. Connect your headset

1. Plug your headset into your PC with a USB cable.
2. Put on your headset. When it asks **Allow USB debugging?**, tick **Always allow from this computer** and select **Allow**.
3. In SteamVR, open **Settings → Quest Root Tools** and select **Find Headset**.
4. If your root manager asks whether to give **Shell** root access, allow it.
5. Once **Status** says *Connected*, you can unplug the cable.

That's it! The add-on remembers your headset and connects to it over Wi-Fi from now on.

> [!IMPORTANT]
> Your headset turns wireless ADB off whenever it restarts. If **Status** says *Can't reach headset* after a restart, plug it in and select **Find Headset** again.

## Using it

Once it's connected, move **Display Brightness** in SteamVR's video settings, or **Brightness** in Quick Settings in VR. You can also use the slider on the add-on's own settings page. They all stay in step.

> [!NOTE]
> The first time you set it up, SteamVR might not show its brightness slider in VR until you restart SteamVR once. After that, it shows up right away.

## Settings

You'll find these in **SteamVR Settings → Quest Root Tools**.

| Setting | What it does |
| --- | --- |
| **Status** | Whether it's connected, or what's stopping it from working. |
| **Headset Temperature** | How hot your headset's processor is, and whether it's slowing itself down to cool off, which can make the picture stutter. Around 70–85 °C is normal while streaming. |
| **Control Brightness** | Turn this off to put your headset back to normal brightness and hide SteamVR's brightness slider. |
| **Brightness** | How bright your screen is, from the dimmest the backlight can go up to full. It's the same as SteamVR's Display Brightness. |
| **Smooth Changes** \* | Fades between brightness levels instead of jumping straight to the new one. |
| **Reset When SteamVR Closes** \* | Sets your headset back to normal brightness when you close SteamVR. |
| **Check Brightness Every** \* | Your headset can go back to normal brightness after it sleeps, so the add-on sets it again this often. |
| **Night Display** | Makes the picture warmer. It's the same as Night display in your Quest's quick settings, and they stay in step. Needs root. (SteamVR's own Night Mode doesn't work through Virtual Desktop, so use this instead.) |
| **Warmth** | How warm Night Display makes the picture, from 2200 to 10000 K. Lower is warmer, and above about 6500 it gets cooler (bluer) than normal. 2200 is the warmest your headset can go. |
| **Microphone Noise Reduction** | How hard your headset filters its microphone. **Gentle** limits how much it takes away, so it cuts into your voice less. **Off** sounds the most natural, but lets in more background noise. It goes back to normal by itself after SteamVR closes, the next time something opens the microphone. Quest 2 only for now. Needs root. |
| **Screen Off When Taken Off** | Turns the screen off while you're not wearing the headset, and fades it back in when you put it on. |
| **Tell SteamVR When It's Taken Off** \* | Lets SteamVR and your games know when you take the headset off, so they can pause and SteamVR's own idle settings work. |
| **Fan Boost** | Runs the fan faster than normal (at **Fan Boost Speed**) while SteamVR is open. It's louder, but keeps the headset cooler. **Auto** only does it while your headset is slowing down to cool off. Off unless you change it. |
| **Fan Boost Speed** | How fast Fan Boost runs the fan, from 40% to 100% (about 10,000 rpm). If the headset wants the fan faster on its own, it still gets it. |
| **Use Guardian as Play Area** | Sets SteamVR's play area and chaperone to your Guardian. See [Guardian as Play Area](#guardian-as-play-area). |
| **Camera Passthrough** | Lets you see around you in SteamVR's Room View, using the headset's cameras. Quest 2 only for now. Off unless you turn it on. See [Camera Passthrough](#camera-passthrough). |
| **Noise Reduction** | Cleans up the grainy look of Room View, especially in dim rooms. Higher is smoother. 0 shows the cameras' plain pictures. |
| **Hand Models** | Shows a hand instead of a controller for Virtual Desktop's tracked hands. Needs root. Off unless you turn it on. See [Hand Tracking](#hand-tracking). |
| **One Hand, One Controller** | Lets you use hand tracking on one hand while holding a controller in the other. Needs root. Off unless you turn it on. See [Hand Tracking](#hand-tracking). |
| **Find Headset** | If your headset is plugged in with USB, it switches it to wireless and saves its address. If not, it looks for your headset on your network. |
| **Setup Guide** | Opens this guide. |
| **Enter Address Manually** \* | Opens a window on your desktop where you can type in the IP address and port yourself. The port is 5555 unless you changed it. |
| **Follow Virtual Desktop** \* | If your headset gets a new IP address, the add-on finds it again through Virtual Desktop's connection. |

\* Only shows up when **Advanced Settings** is set to **Show**, at the bottom left of SteamVR's settings.

Some settings only show up while the one above them is on.

The buttons that open things (like **Enter Address Manually**) open on your PC's desktop. If you're in VR, you can see them through Virtual Desktop's desktop view.

## Guardian as Play Area

Virtual Desktop gives SteamVR a placeholder play area, so SteamVR's chaperone doesn't match your Guardian. With **Use Guardian as Play Area** on (it is unless you turn it off), the add-on sets SteamVR's play area and chaperone to your Guardian's exact shape, and keeps it up to date when you redraw your Guardian or recenter.

It needs you to hold your head still for a moment to line things up, so it might take a few seconds after you put the headset on. Without root, it uses the rectangle inside your Guardian instead of its exact shape.

## Hand Tracking

Both of these only work through Virtual Desktop, and need root and hand tracking turned on in Virtual Desktop's settings.

**One Hand, One Controller** lets you put one controller down and use that hand with hand tracking, while still holding the other controller. Virtual Desktop already has this mode built in, but only offers it on headsets it thinks support it, so it doesn't show up on a Quest 2 even when root makes it work. The add-on turns it on for you.

- Virtual Desktop restarts on your headset when you change this setting, so your stream drops for a few seconds.
- Virtual Desktop turns off its body tracking while this is on, since the headset can't do both at once.

**Hand Models** shows Meta's hand (the same one Virtual Desktop shows in the headset) for Virtual Desktop's tracked hands in SteamVR, instead of a controller.

- The first time you turn it on, Virtual Desktop restarts on your headset so the add-on can get the hand shape from it. After that it's saved next to the add-on. Restart SteamVR once it's made, so the fingers can move.
- Each finger curls and spreads like yours, and the thumb swings across the palm, following the finger tracking Virtual Desktop sends. Each part of a finger turns as one piece, so it's close but not exact. Games that show their own hands, like VRChat, still use your real finger movements.

## Camera Passthrough

> [!WARNING]
> Camera Passthrough was made for the **Quest 2**, and probably won't work on other headsets like the Quest 3 or 3S yet. Their cameras work differently, so the part that reads them would need to be redone for each one. The rest of the add-on doesn't depend on it, so it's safe to leave off.

Turn on **Camera Passthrough** in **SteamVR Settings → Quest Root Tools**, then restart SteamVR. Double-click the system button on your controller (or go to **Settings → Camera** in SteamVR) to open Room View, and you'll see around you.

The picture is put together from all four of the headset's tracking cameras, the same way the Quest's own passthrough does it. Each eye gets its own view, taken from where that eye is, so it lines up with your surroundings and looks 3D. It's black and white, since that's what the cameras see, and it updates 25 times a second.

- The very first time, it uses typical camera settings while it reads your headset's own calibration. Restart SteamVR once more after that and it'll line up as well as it can.
- It works out how far away things are, but not perfectly. Your hands and anything else close to you will be a little out of place, and walls can still bend a bit as you turn your head.
- Opening Room View can take a few seconds the first time in each session, and shows plain gray until the picture arrives.
- It only works through Virtual Desktop.

The first time you look around in Room View, the add-on works out how late the cameras' pictures arrive, so the view lines up with your head better after a few seconds of moving.

In a dim room the cameras get grainy. **Noise Reduction** smooths that out by blending each picture with the ones before it, following your head as it turns so the room stays sharp. Anything that moves comes straight from the newest picture, so it doesn't leave a trail. It changes right away too.

It uses a bit of extra Wi-Fi while Room View is open, and nothing while it isn't.


**Status says *Root access needed*.** Open your root manager on the headset (like Magisk) and allow root access for **Shell**. Then select **Find Headset** again.

**Status says *Headset not supported*.** Your headset is rooted, but it doesn't have the display service this add-on uses. It might be a different model or a different version of Horizon OS.

**Status says *ADB not installed*.** Follow [Get ADB](#2-get-adb) above. If you keep `adb.exe` somewhere else, you can point the add-on to it by adding `"adb_path": "D:\\path\\to\\adb.exe"` under `driver_quest_brightness` in `Steam\config\steamvr.vrsettings` while SteamVR is closed.

**Status says *Can't reach headset*.** Make sure your headset is on and using the same Wi-Fi as your PC. If it was restarted, plug it in and select **Find Headset** again.

**Status says *Allow USB debugging*.** Put on your headset and accept the prompt. If you don't see one, unplug the cable and plug it back in.

**Room View says *Camera communication failed*.** Make sure **Camera Passthrough** is on and you restarted SteamVR after turning it on. Close any camera viewer you have open on your PC, since only one thing can use the cameras at a time.

**The screen stayed off after I closed SteamVR.** Put the headset on. If SteamVR closed while the screen was off, the headset turns it back on by itself once it sees you're wearing it.

**It flashes bright for a moment sometimes.** That's normal when your refresh rate changes. The add-on sets the brightness back within about a fifth of a second.

**The screen turns off while I'm wearing it.** The face sensor between the lenses might be blocked or not seeing your face, for example with some third-party facial interfaces. Turn off **Screen Off When Taken Off**.

**I want normal brightness back right now.** Turn off **Control Brightness**, or restart your headset.

## Uninstalling

Double-click `uninstall.cmd`, restart SteamVR, then delete the folder.

The add-on also leaves small helper scripts on your headset. Restarting your headset stops them, and if you want them gone completely, run this with your headset connected:

```
adb shell rm /data/local/tmp/quest_brightness_watch.sh /data/local/tmp/quest_brightness.pid /data/local/tmp/quest_fan_boost.sh /data/local/tmp/quest_fan.pid /data/local/tmp/quest_fan.level /data/local/tmp/quest_screen_off /data/local/tmp/qcam /data/local/tmp/qcam.log
```

If you used **One Hand, One Controller**, turn it off before uninstalling to put Virtual Desktop's setting back the way it was.

## Building from source

You'll need Visual Studio 2022 with the **Desktop development with C++** workload.

```
build.cmd
```

The driver is built into `quest_brightness\bin\win64`. To try your build, register that folder with SteamVR:

```
"C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe" adddriver "%CD%\quest_brightness"
```

If your checkout's path is very long, pass a shorter build folder, like `build.cmd C:\temp\qrs-build`.

### How it works

On the Quest 2, brightness isn't a dimmer. The backlight flashes once per frame, and brightness is how long each flash lasts. The kernel maps Android's 0–255 brightness onto a narrow range of flash lengths (`qcom,mdss-dsi-bl-min-level` 800 to `bl-max-level` 1200 in the device tree), so even "0" is two thirds of full.

After that mapping, the kernel multiplies the level by a scale that has no lower limit (`sv_bl_scale` on the DSI connector). Qualcomm's display service lets you set it as a percentage:

```
su -c 'vndservice call display.qservice 48 i32 0 i32 <percent>'
```

Command 48 is `SetDisplayBrightnessScale`. It was found by disassembling the display service's command table on Horizon OS v2.5, so it may be different on other versions. The add-on checks for the service before using it, but not the command number.

The add-on marks the Virtual Desktop headset as supporting analog gain (`Prop_DisplaySupportsAnalogGain_Bool` and the min/max gain properties), which makes SteamVR show its own brightness slider. It watches `steamvr/analogGain` and sends the matching percentage over ADB. Fades run as one shell loop on the headset, so they only take one trip over Wi-Fi.

Magisk starts a whole Android process to log each use of `su`, so the add-on asks for root once and keeps that shell open for the small things it does every few seconds.

The kernel re-sends the unscaled level whenever the refresh rate changes (`dsi_display_dfps_update`). The scale itself survives, so a small script on the headset (`/data/local/tmp/quest_brightness_watch.sh`) watches the flash length in `/sys/class/drm/sde-crtc-*/backlight_timing`. When it changes, the script writes the backlight's own value back to `/sys/class/backlight/panel0-backlight/brightness`, which makes the kernel apply the scale again.

The Quest's face sensor is handled by the headset's helper chip, which only reports "on" or "off". When the Quest's sleep setting is turned off, Meta's power service ignores it, but the sensor service still logs every change (`SensorService: Received Powerstate PROX_ON` / `PROX_OFF`). The add-on follows those lines with `adb logcat`, which doesn't need root. Taking the headset off only counts after a second and a half, so adjusting it doesn't blank the screen. The add-on also adds a `/proximity` input to the headset, which is what SteamVR uses to know whether a headset is being worn.

When the screen is turned off, the add-on leaves a note on the headset (`/data/local/tmp/quest_screen_off`) with the brightness to go back to. If SteamVR closes or crashes before turning it back on, the watcher script sees the note, checks the face sensor's latest state in the log about once a second, and turns the screen back on once the headset has been worn for a few seconds.

The fan driver limits the fan to the `max-rpm` in the device tree (7000), and pulls it back down within a few seconds if anything goes past it. Fan Boost runs a small script (`/data/local/tmp/quest_fan_boost.sh`) that writes the chosen power (Fan Boost Speed, out of 255) to the fan's `pwm` file every half second; full power keeps it at about 10,000 rpm. It only ever raises the value, so if the fan driver wants more because the headset is hot, it gets it. The add-on rewrites the chosen power in `/data/local/tmp/quest_fan.level` each time it checks in. When the script stops, the driver takes over again. If SteamVR closes without the add-on getting to stop it (for example when another add-on crashes SteamVR), the script notices the add-on hasn't checked in for 3 minutes and stops by itself.

#### Camera Passthrough

The cameras are read by a small helper the add-on copies to the headset (`/data/local/tmp/qcam`). It borrows the camera buffers from the headset's sensors service once, then sends pictures to the PC over Wi-Fi (port 27800). Only your PC can watch them: the add-on makes a new random key each time, and the helper turns away anything that doesn't have it. Its source and a desktop camera viewer are in [`helper`](helper), along with how it works.

SteamVR's Room View was made for the Valve Index, whose cameras are part of the headset itself. Here the headset belongs to Virtual Desktop's driver, so the add-on hooks Virtual Desktop's headset as SteamVR adds it (`IVRServerDriverHost::TrackedDeviceAdded`) and answers SteamVR's request for its `IVRCameraComponent_003`. To get there in time, the add-on loads with the headset drivers (`hmd_presence` in its manifest, and a high `loadPriority`). Frames go to SteamVR as YUYV (like the Index sends them, which SteamVR's edge and ghost styles need) through the block queue Room View reads from (`/lighthouse/camera/raw_frames`, `IVRBlockQueue_005`), with each frame's capture time in its paths. The approach follows [openvr_camera_sim](https://github.com/Rectus/openvr_camera_sim).

Each eye's picture is a 960x960 view from that eye, 150° across, so there's plenty to spare around the edges when you turn. It has to be the same size as the Index's camera, since SteamVR smears YUYV frames of any other. To fit that much without getting blurry, it's stored like a fisheye photo, and `GetCameraDistortion` tells SteamVR how to straighten it as it draws. Room View shows each picture on big flat surfaces around you and has no idea how far away things are, so on its own everything bends and slides when you move your head sideways. To fix that, the add-on works out how far away things are, and redraws the view for where your head is now:

- **Distances:** for each direction on a 3° grid around the head, it tries 60 distances from 22 cm to 20 m. At the right one, the cameras that see that spot agree on what's there (normalized cross-correlation on 7x7 patches). Blank walls don't say much, so neighbouring directions are pulled together (semi-global matching), and last frame's distances are moved along with the head and used as a starting point. Bright lights are skipped, since their glare looks different to each camera, and it takes more to believe something's close near one. A quarter of the directions get measured each frame, plus any where the picture changed.
- **Smoothing:** any bump in those distances bends straight walls, so they're blurred a lot before anything is drawn on them. That puts things about half a degree out of place, which is much harder to notice.
- **Hands:** the room comes first, like with Meta's own passthrough. Anything new in front of it is left out of the distances (unless it's big and stays put for a while), so the wall behind your hand stays put when your hand passes by. Your hand is drawn flat on the room, which keeps its shape but puts it a little out of place (about 2° at 40 cm). Giving hands their own distance bent either the fingers or the wall behind them.
- **Timing:** Virtual Desktop's head positions and the cameras' pictures each have their own delay. When your head speeds up or slows down, only the right delay makes one picture line up with the one before it, so the add-on keeps score for a range of delays (-20 to 80 ms) and uses the best. When a game drops to half the headset's refresh rate, head positions come in half as often and the delay gets about 22 ms shorter. The add-on watches for that and switches to the right delay within half a second. A second, shorter score catches any other sudden jumps within a few seconds. The pictures' timestamps wobble by a few ms, so they're also evened out to the cameras' steady 25 a second.
- **Drawing:** as soon as a picture is ready, and once more before the next one (so about 50 times a second, or about 80 while you lean or walk), it takes SteamVR's head position from 20 to 36 ms ago, since SteamVR still corrects newer ones and that shakes the room. It moves that ahead by your head's speed so the room doesn't trail behind, follows each eye's rays out to what they land on, and finds that spot in the cameras. That's done every 16 pixels and filled in between. Each picture is drawn using the distances from the one before it, moved along with the head, while its own are worked out for the next one. From the headset having a picture to it being drawn takes about 27 ms. The pictures are sharpened a little first, since they get resampled twice on the way to your eyes. It uses each camera's position, lens and fisheye distortion (Meta's Fisheye62) from the calibration the headset keeps refining as it's used (`/persist/calibration/online`), or the factory one (`/persist/calibration/camera_calibration.json`) if that's missing or looks wrong.

Each eye mostly uses the lower camera on its own side, and the others fill in where it can't see. Cameras fade into each other near the edges of their view, and their brightness is matched where they overlap, since each one sets its own exposure. In a simulated room with a head swaying at 0.5 m/s, things typically end up about 0.4° from where they should be, against 0.75° or more when everything was assumed to be 1.5 m away. If `passthrough_nr.dll` is missing or there's no head position, it falls back to that fixed distance (`passthrough_distance_cm`). All of this uses about four processor cores on a Ryzen 7 5800X, only while Room View is open. The upper cameras are sent at half size (`passthrough_top_factor`), since they only fill the edges.

Noise reduction works on each camera's own picture before that. It keeps a running average, and before blending in a new picture it moves the average along with the head, both turning and leaning (from SteamVR's head position at each picture's capture time and the distances above, run through the camera's lens model on a coarse grid). Where the average doesn't match the new picture by more than the grain could explain, something moved, so that spot comes from the new picture instead, with a light edge-keeping smooth. Matching is judged on 4x4 block averages (a quarter of the grain, so dim movement still shows up, spread to the blocks around them) and on each pixel against its 3x3 neighbourhood. The grain is measured from each camera as it goes (the median gap between pixels and their neighbourhood). The average is also kept within its 3x3 neighbourhood's range, and resampled with Catmull-Rom so carrying it along doesn't blur it. It runs on the PC, about 13 ms a frame spread over four threads. It and the distance and drawing work live in their own `passthrough_nr.dll` next to the driver, which is picked up again within a second whenever it changes, so it can be updated while SteamVR runs.

#### Guardian, heat and night display

The Guardian service reports its state with `dumpsys activity service com.oculus.guardian`, which doesn't need root: the boundary in use, where it's anchored in the headset's tracking space (`worldFromGravityAlignedAnchor`), the play area rectangle (`runtime_stage_space`) and the head's pose. The boundary's outline is in `/data/user/0/com.oculus.guardian/files/guardian/guardian_info.json`, which needs root. Virtual Desktop gives SteamVR poses in its own space, so while your head is still, the add-on compares the head's pose from the Guardian service with SteamVR's (`GetRawTrackedDevicePoses`). Both spaces have up in the same direction, so that gives a turn and a shift between them. The outline goes to SteamVR as chaperone JSON on the headset (`Prop_DriverProvidedChaperoneJson_String`), with the largest rectangle that fits inside it, centred on SteamVR's origin, as the play area.

Night Display is the Quest compositor's own "night shift". It's kept in Meta's preference store as `night_shift_activated` and `night_shift_color_temperature`, which the add-on reads and sets with `oculuspreferences` (root only). The compositor applies a change straight away. It expects 2219 to 6504 K, but only logs a warning outside that. Its formula stays close to real colours well past 10000 K, but below about 2200 K it turns back around and ends up blue, so the slider stops there. SteamVR's own Night Mode toggle can be shown with `Prop_DisplayAllowNightMode_Bool`, but it never reaches the driver, so the add-on has its own setting.

Temperatures come from `/sys/class/thermal`, readable without root. The headset counts as slowing down when a CPU or GPU's top speed is held below its normal maximum (`scaling_max_freq` against `cpuinfo_max_freq`, and the GPU's `max_gpuclk`), or Android reports a thermal status, for three check-ins in a row (speed caps come and go briefly for other reasons too).

#### Microphone

The Quest 2's audio chip has its own noise and echo filter, with controls that `tinymix` can change (root only). `MIC DSP MaxNR for AEC` is the most it may turn sound down, and Android sets it to 0, which means no limit. Gentle sets it to 10362 (10 dB), and Off turns on `Mic DSP Bypass`. Android puts its own values back whenever an app opens the microphone, so the add-on checks them every few seconds.

#### Hand tracking

Virtual Desktop's headset app has a full "multimodal" mode (each hand uses its controller while the controller is active, and hand tracking otherwise), turned on by its `UseMultiModal` setting. It only sets that from its Hand Tracking checkbox when the headset reports support for Meta's `XR_META_simultaneous_hands_and_controllers`, but it never asks for that property, so the checkbox never turns it on. The add-on stops Virtual Desktop, adds `"UseMultiModal":true` to `files/.config/Virtual Desktop/SharedUserSettings.json` in Virtual Desktop's app data (root), and starts it again. Removing it works the same way.

For Hand Models, the add-on restarts Virtual Desktop with a small library loaded into it (`libqhands.so`, source in [`helper`](helper)). It asks the headset for Meta's hand mesh (`xrGetHandMeshFB`) on the hand trackers Virtual Desktop already makes, saves it to Virtual Desktop's cache folder, and changes nothing else. The add-on copies it to the PC, moves it into the frame Virtual Desktop uses for its hand devices (measured against the wrist joint on a Quest 2), and writes it as SteamVR render models in `resources\rendermodels`. Each finger bone becomes its own part (from the mesh's joint weights) with a `joystick` motion, which turns it about one fixed point by two angles: its curl, then its sideways turn (the thumb's first bone swings toward the palm instead). The real finger curls joint by joint and turns sideways at its knuckle, so each part's point is fitted to follow that over the whole range. The parts follow two-axis inputs the add-on adds to the hand device (`/input/hand_thumb` to `/input/hand_little`), filled in from the finger pose Virtual Desktop sends (`IVRDriverInput::UpdateSkeletonComponent`, read by wrapping it): each of the model's bones is pointed the way the same bone points in that pose (after lining up the two palms), keeping the model's own bone lengths, and then each part's two angles are picked to land it there while keeping the joints joined. SteamVR only links a model's parts to input when the device starts, so the add-on also wraps the hand devices' `Activate` and sets `Prop_RenderModelName_String` on `HANDL` and `HANDR` right after Virtual Desktop's own setup, and puts their own models back if you turn it off. The mesh isn't included with the add-on, since it's Meta's.

Nothing on the headset's system partitions is touched, and everything resets when the headset restarts.

Any adb processes the driver starts are put in a Windows job that closes with SteamVR, even if SteamVR crashes. An adb server you started yourself is never touched.

## License

MIT, see [LICENSE](LICENSE). Includes `openvr_driver.h` from Valve's [OpenVR SDK](https://github.com/ValveSoftware/openvr) (BSD 3-Clause, see `third_party/openvr/LICENSE`).

This project isn't affiliated with Meta, Valve or Virtual Desktop.
