# Quest Root Tools for SteamVR

SteamVR add-ons for **rooted** Meta Quest headsets, for when you play through **Virtual Desktop**.

Right now there's one: **Quest Headset Brightness**.

> [!WARNING]
> These need a rooted headset. If yours isn't rooted, they won't do anything. Your headset won't be harmed, but the add-on's status will just say it needs root access.

## Quest Headset Brightness

Turn your Quest's screen down further than it normally allows, right from SteamVR.

Even at its lowest brightness setting, the Quest 2's screen is still pretty bright, especially in a dark room. That's because the Quest only lets you use a small part of what the backlight can do. Dimming the picture with an overlay doesn't really help, since the backlight stays just as bright behind it.

This add-on dims the actual backlight, all the way down to 1% of full brightness. You control it with the **Display Brightness** slider SteamVR already has (the one Valve Index owners get), in SteamVR's video settings and in Quick Settings in VR.

- Changes fade smoothly instead of jumping, so they're easier on your eyes.
- The slider is spaced so every step looks like about the same change.
- It stays dim when your refresh rate changes, like when Virtual Desktop switches between desktop mode and VR mode.
- It can set your headset back to normal brightness when you close SteamVR, so the Quest's own menus aren't dim.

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
3. In SteamVR, open **Settings → Quest Headset Brightness** and select **Find Headset**.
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

You'll find these in **SteamVR Settings → Quest Headset Brightness**.

| Setting | What it does |
| --- | --- |
| **Status** | Whether it's connected, or what's stopping it from working. |
| **Control Brightness** | Turn this off to put your headset back to normal brightness and hide SteamVR's brightness slider. |
| **Brightness** | How bright your screen is, from the dimmest the backlight can go up to full. It's the same as SteamVR's Display Brightness. |
| **Smooth Changes** | Fades between brightness levels instead of jumping straight to the new one. |
| **Reset When SteamVR Closes** | Sets your headset back to normal brightness when you close SteamVR. |
| **Find Headset** | If your headset is plugged in with USB, it switches it to wireless and saves its address. If not, it looks for your headset on your network. |
| **Enter Address Manually** | Opens a window on your desktop where you can type in the IP address and port yourself. The port is 5555 unless you changed it. |
| **Setup Guide** | Opens this guide. |
| **Follow Virtual Desktop** | If your headset gets a new IP address, the add-on finds it again through Virtual Desktop's connection. |
| **Check Brightness Every** | Your headset can go back to normal brightness after it sleeps, so the add-on sets it again this often. |

**Status** is filled in by the add-on, so changing it yourself doesn't do anything.

The buttons that open things (like **Enter Address Manually**) open on your PC's desktop. If you're in VR, you can see them through Virtual Desktop's desktop view.

## Troubleshooting

**Status says *Root access needed*.** Open your root manager on the headset (like Magisk) and allow root access for **Shell**. Then select **Find Headset** again.

**Status says *Headset not supported*.** Your headset is rooted, but it doesn't have the display service this add-on uses. It might be a different model or a different version of Horizon OS.

**Status says *ADB not installed*.** Follow [Get ADB](#2-get-adb) above. If you keep `adb.exe` somewhere else, you can point the add-on to it by adding `"adb_path": "D:\\path\\to\\adb.exe"` under `driver_quest_brightness` in `Steam\config\steamvr.vrsettings` while SteamVR is closed.

**Status says *Can't reach headset*.** Make sure your headset is on and using the same Wi-Fi as your PC. If it was restarted, plug it in and select **Find Headset** again.

**Status says *Allow USB debugging*.** Put on your headset and accept the prompt. If you don't see one, unplug the cable and plug it back in.

**It flashes bright for a moment sometimes.** That's normal when your refresh rate changes. The add-on sets the brightness back within about a fifth of a second.

**I want normal brightness back right now.** Turn off **Control Brightness**, or restart your headset.

## Uninstalling

Double-click `uninstall.cmd`, restart SteamVR, then delete the folder.

The add-on also leaves a small helper script on your headset. Restarting your headset stops it, and if you want it gone completely, run this with your headset connected:

```
adb shell rm /data/local/tmp/quest_brightness_watch.sh /data/local/tmp/quest_brightness.pid
```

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

The kernel re-sends the unscaled level whenever the refresh rate changes (`dsi_display_dfps_update`). The scale itself survives, so a small script on the headset (`/data/local/tmp/quest_brightness_watch.sh`) watches the flash length in `/sys/class/drm/sde-crtc-*/backlight_timing`. When it changes, the script writes the backlight's own value back to `/sys/class/backlight/panel0-backlight/brightness`, which makes the kernel apply the scale again.

Nothing on the headset's system partitions is touched, and everything resets when the headset restarts.

Any adb processes the driver starts are put in a Windows job that closes with SteamVR, even if SteamVR crashes. An adb server you started yourself is never touched.

## License

MIT, see [LICENSE](LICENSE). Includes `openvr_driver.h` from Valve's [OpenVR SDK](https://github.com/ValveSoftware/openvr) (BSD 3-Clause, see `third_party/openvr/LICENSE`).

This project isn't affiliated with Meta, Valve or Virtual Desktop.
