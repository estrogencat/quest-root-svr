#!/usr/bin/env python3
# shows the quest's cameras in a 2x2 grid over wifi.
# it pushes the on-device helper, injects it into the sensors service once, then reads frames
# straight from a tcp socket over wifi. nothing on the headset is paused while it streams.
#
#   python qcam_view.py                 # 320x240 cells
#   python qcam_view.py --factor 4      # smaller, less bandwidth
#   python qcam_view.py --bench         # no window, just print the frame rate
import argparse, os, secrets, socket, subprocess, sys, tempfile, time, tkinter as tk

try:
    from PIL import Image, ImageTk  # optional: much faster display than tk's own loader
    HAVE_PIL = True
except ImportError:
    HAVE_PIL = False

HERE = os.path.dirname(os.path.abspath(__file__))
DEV = "/data/local/tmp/qcam"
MAGIC = b"QC4FRAME"
NC = 4


def adb(serial, *args, **kw):
    cmd = ["adb"] + (["-s", serial] if serial else []) + list(args)
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def kill_stragglers(serial):
    adb(serial, "shell", "su -c 'pkill -9 -x qcam; true'")


def start_device(serial, factor, port, direct=False):
    # next to this script, or where the steamvr driver keeps its copy
    local = next((p for p in (os.path.join(HERE, "qcam"),
                              os.path.join(HERE, "..", "quest_brightness", "resources", "qcam"))
                  if os.path.exists(p)), None)
    if not local:
        sys.exit("qcam binary not found (build it, or keep it next to this script)")
    kill_stragglers(serial)
    time.sleep(0.5)
    if adb(serial, "push", local, DEV).returncode:
        sys.exit("adb push failed - is the headset connected?")
    adb(serial, "shell", "su -c 'chmod 755 %s'" % DEV)
    key = secrets.token_hex(16)  # the helper only sends pictures to whoever has this
    adb(serial, "shell", "su -c 'QCAM_KEY=%s nohup %s %s %d %d >/data/local/tmp/qcam.log 2>&1 &'"
        % (key, DEV, "net" if direct else "tcp", factor, port))
    # wait for it to inject and start listening
    for _ in range(20):
        time.sleep(0.3)
        log = adb(serial, "shell", "cat /data/local/tmp/qcam.log").stdout
        if "QCAM_LISTENING" in log:
            break
        if "not found" in log or "failed" in log:
            sys.exit("device helper failed:\n" + log)
    if not direct:
        adb(serial, "forward", "tcp:%d" % port, "tcp:%d" % port)
    return key


class Cells(list):
    stamp = 0  # headset time (ms) when the last frame was sent


def recvall(sock, n):
    out = bytearray()
    while len(out) < n:
        b = sock.recv(n - len(out))
        if not b:
            return None
        out += b
    return bytes(out)


def read_frame(sock, cell_bytes, cells):
    # resync to the magic, then read the cells that changed (the rest keep their last picture)
    hdr = recvall(sock, len(MAGIC))
    if hdr is None:
        return None
    while hdr != MAGIC:
        b = sock.recv(1)
        if not b:
            return None
        hdr = hdr[1:] + b
    m = recvall(sock, 5)
    if m is None:
        return None
    cells.stamp = int.from_bytes(m[1:5], "little")
    for i in range(NC):
        if m[0] & (1 << i):
            c = recvall(sock, cell_bytes)
            if c is None:
                return None
            cells[i] = c
    return cells


def tile(cells, cw, ch):
    # 2x2 grid as one grayscale image, row by row (cheap bytes work, no per-pixel python)
    grid = bytearray()
    for half in (0, 2):
        left, right = cells[half], cells[half + 1]
        for y in range(ch):
            grid += left[y * cw:(y + 1) * cw]
            grid += right[y * cw:(y + 1) * cw]
    return bytes(grid)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-f", "--factor", type=int, default=2, help="2=320x240 cells, 4=160x120")
    ap.add_argument("-p", "--port", type=int, default=27800)
    ap.add_argument("-s", "--serial", default=None, help="adb serial, e.g. 192.168.0.171:5555")
    ap.add_argument("--bench", action="store_true", help="no window, just measure fps")
    ap.add_argument("--delay", type=int, default=90,
                    help="ms of buffering to smooth out wifi hiccups (higher = smoother, more lag)")
    ap.add_argument("--adb", action="store_true",
                    help="send video through the adb connection instead of straight over wifi (slower)")
    a = ap.parse_args()
    cw, ch = 640 // a.factor, 480 // a.factor
    cell_bytes = cw * ch

    # over wifi adb, connect straight to the headset: adb's own tunnel is what made video come in bursts
    host = a.serial.rsplit(":", 1)[0] if a.serial and ":" in a.serial else None
    direct = host is not None and not a.adb
    key = start_device(a.serial, a.factor, a.port, direct)
    sock = socket.create_connection((host if direct else "127.0.0.1", a.port), timeout=5)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    sock.sendall(key.encode())
    sock.settimeout(10)  # the headset spends a few seconds learning which buffer is which camera
    blank = bytes(cell_bytes)
    cells = Cells([blank] * NC)

    if a.bench:
        t0 = time.time()
        n = 0
        while time.time() - t0 < 3.0:
            if read_frame(sock, cell_bytes, cells) is None:
                break
            n += 1
        dt = time.time() - t0
        print("%.1f fps (%dx%d cells)" % (n / dt, cw, ch))
        sock.close()
        kill_stragglers(a.serial)
        return

    import threading
    gw, gh = cw * 2, ch * 2
    tmp = os.path.join(tempfile.gettempdir(), "qcam_frame.pgm")
    header = ("P5 %d %d 255 " % (gw, gh)).encode()
    root = tk.Tk()
    root.title("Quest cameras" + ("" if HAVE_PIL else "  (install pillow for smoother video)"))
    canvas = tk.Canvas(root, width=gw, height=gh, highlightthickness=0, bg="black")
    canvas.pack()
    item = canvas.create_image(0, 0, anchor="nw")

    def make_image(grid):
        if HAVE_PIL:
            return ImageTk.PhotoImage(Image.frombytes("L", (gw, gh), grid))
        with open(tmp, "wb") as f:   # tk's loader reads pgm from a file, not from bytes
            f.write(header)
            f.write(grid)
        return tk.PhotoImage(file=tmp)

    # read frames in the background. wifi tends to hold a frame back and then deliver two at once,
    # so instead of showing frames as they arrive, show each one at the time the headset sent it
    # (plus a small fixed delay), which plays them back as evenly as they were captured.
    import collections
    queue = collections.deque()
    offsets = collections.deque(maxlen=150)   # arrival minus send time, for the last few seconds
    latest = {"grid": None, "seq": 0}
    rx = {"n": 0}
    stop = threading.Event()
    lock = threading.Lock()

    def reader():
        while not stop.is_set():
            try:
                got = read_frame(sock, cell_bytes, cells)
            except OSError:
                got = None
            if got is None:
                break
            grid = tile(got, cw, ch)
            now_ms = time.monotonic() * 1000
            with lock:
                offsets.append(now_ms - got.stamp)
                queue.append((got.stamp, grid))
                while len(queue) > 30:
                    queue.popleft()
                rx["n"] += 1
        stop.set()

    th = threading.Thread(target=reader, daemon=True)
    th.start()

    state = {"t": time.time(), "shown": -1, "img": None}

    def draw():
        if stop.is_set():
            on_close()
            return
        # the fastest recent arrival is the best-case link delay; play each frame that much
        # (plus the buffer) after it was sent
        now_ms = time.monotonic() * 1000
        with lock:
            if offsets:
                base = min(offsets) + a.delay
                while queue and queue[0][0] + base <= now_ms:
                    latest["grid"] = queue.popleft()[1]
                    latest["seq"] += 1
            grid, seq, got = latest["grid"], latest["seq"], rx["n"]
        if grid is not None and seq != state["shown"]:
            try:
                img = make_image(grid)
            except tk.TclError:
                on_close()
                return
            canvas.itemconfigure(item, image=img)
            state["img"] = img            # keep a ref so it isn't garbage-collected
            state["shown"] = seq
        now = time.time()
        if now - state["t"] >= 0.5:
            inst = got / (now - state["t"])
            state["fps"] = inst if state.get("fps") is None else 0.6 * state["fps"] + 0.4 * inst
            root.title("Quest cameras  ·  %.0f fps" % state["fps"])
            state["t"] = now
            rx["n"] = 0
        root.after(4, draw)               # check often so frames go up right on time

    def on_close():
        stop.set()
        try:
            sock.close()
        except OSError:
            pass
        kill_stragglers(a.serial)
        try:
            root.destroy()
        except tk.TclError:
            pass

    root.protocol("WM_DELETE_WINDOW", on_close)
    root.after(16, draw)
    root.mainloop()


if __name__ == "__main__":
    main()
