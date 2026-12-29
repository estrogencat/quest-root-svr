# Camera helper and viewer

`qcam` is the small program the add-on runs on your headset for **Camera Passthrough**. It reads
the Quest's four tracking cameras and sends them to your PC over Wi-Fi. `qcam_view.py` uses the
same helper to show the cameras in a window on your PC, which is handy for checking that they work.

The prebuilt helper ships with the add-on at `quest_brightness/resources/qcam`.

## The viewer

You'll need the same things as the add-on (a rooted headset, root allowed for **Shell**, and
ADB), plus **Python 3**. It runs on the standard library alone, but `pip install pillow` makes the
video a lot smoother.

```
python qcam_view.py --serial 192.168.0.171:5555
```

A window opens with the four cameras in a 2x2 grid, and the title shows the frame rate. Use
`--factor 4` for smaller, lighter frames (160x120 each) if your Wi-Fi is slow, or `--factor 1` for
full 640x480. Leave out `--serial` if only one device is connected.

Video goes straight to your PC over Wi-Fi rather than through ADB's own connection, which made
it arrive in bursts. If your PC can't reach the headset directly (a firewall or a separate
network), add `--adb` to send it through ADB instead. The viewer also holds video back by a tiny
amount (90 ms) so Wi-Fi hiccups don't show as stutter. Change it with `--delay`, like
`--delay 150` on a busy network, or `--delay 40` for less lag.

Close SteamVR first, since only one helper can run at a time. Close the window to stop.

```
python qcam_view.py --bench        # no window, just print the frame rate
```

## How it works

The Quest's cameras aren't open to apps. The sensors service
(`vendor.oculus.hardware.sensors@1.0-service`) keeps every camera frame in dma-buf buffers, which
can't be read from another process with `process_vm_readv`. So `qcam` attaches to the service just
long enough to run a few calls inside it: open a socket back to us and `sendmsg` the buffers' file
descriptors with `SCM_RIGHTS`. It then detaches, maps the buffers itself and reads frames straight
from them. Nothing on the headset is paused while it streams, and capture is only limited by the
cameras (about 25 fps) and your Wi-Fi.

Each buffer is a 640x480 8-bit grayscale frame. The service keeps 10 buffers per camera, in camera
order, and each camera alternates a normal picture of the room with a near-black one used to track
the controllers. Which buffers get which changes from boot to boot (and sometimes while it runs),
so `qcam` sorts each camera's buffers by brightness as frames come in. In a dim room both kinds sit
near the sensor's black level and can be only a few levels apart, so it uses each buffer's smoothed
average over the whole frame, and leaves out buffers the camera has stopped using. When a camera is
covered, both kinds look the same, so it keeps the last sort until it can tell them apart again.

Camera numbers match the `Id`s in the headset's factory calibration,
`/persist/calibration/camera_calibration.json`: 1 and 2 are the lower pair looking forward and
down, 0 and 3 the upper pair looking out to the sides.

### Usage

```
QCAM_KEY=<key> qcam <stream|tcp|net> <factor> <port> <camera mask> [upper factor] [pack]
qcam inject <process name> <library path> [seconds to wait for it]
```

- `net` listens on the port for your whole network, `tcp` only for `adb forward`, and `stream`
  writes to its output for `adb exec-out`.
- `QCAM_KEY` is a key you make up (16 to 64 characters), needed for `net` and `tcp`. Whoever connects
  has to send it first, so nobody else on your network can watch your cameras. The add-on and the
  viewer make a new random one each time. The pictures themselves aren't encrypted.
- `factor` shrinks each picture (1 = 640x480, 2 = 320x240, ...). `upper factor` does the same for
  cameras 0 and 3, which the add-on sends at half size since they only fill the edges of the view.
- `camera mask` picks the cameras, a bit per camera (15 = all four).
- `pack` set to 1 packs the pictures without losing anything, to take up less of your Wi-Fi.

`inject` loads a library into a running app (or one that's about to start, if you give it a wait).
It stops one of the app's idle threads with ptrace, calls `dlopen` in it, and lets it carry on.
The add-on uses it to load `libqhands.so` into Virtual Desktop as it starts, which saves Meta's
hand mesh when Virtual Desktop makes its hand trackers. `libqhands.so` finds OpenXR calls by
swapping the one place in `libdl.so` that every `dlsym` goes through.

In `net` and `tcp` mode it keeps listening after a viewer disconnects, so reconnecting is instant.

Each message is `QC4FRAME`, a byte saying which cameras follow, the time the picture arrived from
the camera in ms (little-endian u32, the headset's clock), then the pictures of just the cameras
that changed. Packed ones start with `QC6FRAME` instead, and each picture comes as 4 strips: a size
(little-endian u32, the top bit means it isn't packed), then the strip. `src/squeeze.h` unpacks them.

Nothing on the headset is modified. Everything resets when the sensors service or the headset
restarts, and the helper leaves only `/data/local/tmp/qcam` and its log.

## Building the helper

`qcam` is a static aarch64 Linux binary. With an aarch64 cross compiler (for example
`gcc-aarch64-linux-gnu` on Debian or Ubuntu, which also works in WSL):

```
aarch64-linux-gnu-gcc -O2 -static -pthread qcam.c -o ../quest_brightness/resources/qcam
```

`libqhands.so` is an Android library, built with clang against the headset's own `libc.so`,
`libdl.so` and `liblog.so` (copy them from `/apex/com.android.runtime/lib64/bionic/` and
`/system/lib64/` with `adb pull`), so no NDK is needed:

```
clang --target=aarch64-linux-android29 -O2 -fPIC -ffreestanding -nostdlib -shared -fuse-ld=lld \
    -Wl,-soname,libqhands.so -Wl,-z,relro,-z,now qhands.c libc.so libdl.so liblog.so \
    -o ../quest_brightness/resources/libqhands.so
```
