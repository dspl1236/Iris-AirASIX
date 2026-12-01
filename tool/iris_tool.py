"""Iris-AirASIX desktop tool: flash the dongle, manage its Wi-Fi list, watch status.

Requires: pyserial, esptool  (pip install -r requirements.txt)
Talks the line protocol documented in main/console.h: one command per line,
replies are single '@{json}' lines, everything else is log output.
"""
import contextlib
import io
import json
import os
import queue
import socket
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import serial
import serial.tools.list_ports

APP = "Iris Tool"
TOOL_VERSION = "0.2.0"
BAUD = 115200
STATUS_POLL_MS = 3000

AUTH = {0: "Open", 1: "WEP", 2: "WPA", 3: "WPA2", 4: "WPA/WPA2", 5: "WPA2-Ent",
        6: "WPA3", 7: "WPA2/WPA3", 8: "WAPI", 9: "OWE", 10: "WPA3-Ent"}
STATE_COLORS = {"online": "#1b7f3b", "connected": "#1f5fa8", "no_internet": "#b36b00",
                "connecting": "#1f5fa8", "searching": "#8a1c1c"}

# Settings the firmware exposes (key, label, hint). Order = display order.
SETTINGS = [
    ("min_rssi", "Minimum signal (dBm)", "Ignore networks weaker than this"),
    ("roam_rssi", "Roam-up signal (dBm)", "A higher-priority network must be at least this strong"),
    ("roam_interval", "Roam scan interval (s)", "How often to look for a better network"),
    ("inet_check", "Internet check (0/1)", "Ping a server to confirm real internet"),
    ("inet_target", "Internet check target", "IPv4 address to ping"),
    ("inet_interval", "Check interval (s)", ""),
    ("inet_fail_max", "Failures before 'no internet'", ""),
    ("noinet_penalty", "Skip no-internet network for (s)", "Only if another network is available"),
    ("car_ip", "Car-side IP / gateway", "Reboot to apply"),
    ("car_mask", "Car-side netmask", "Reboot to apply"),
    ("dns", "DNS given to the car", "Reboot to apply"),
    ("test_ap", "Bench test AP (0/1)", "Classic ESP32 only. Reboot to apply"),
    ("test_ap_ssid", "Bench test AP name", "Reboot to apply"),
    ("usb_eth", "USB Ethernet (0/1)", "ESP32-S3: be the AX88772 on USB (USB console goes away). Reboot"),
    ("tx_power", "Wi-Fi TX power (1/4 dBm)", "8..84, 0 = default. S3 Super Mini: 60 (15 dBm)"),
    ("console_lan", "Console on upstream Wi-Fi (0/1)", "0 = only the car side may connect (safer)"),
    ("fwd_ports", "Forwarded ports", "TCP ports to the head unit on trusted networks, e.g. 23,21; none = off"),
    ("fwd_host", "Head unit address", "Car side, normally 10.42.0.2"),
    ("setup_auto", "Setup hotspot after (s)", "Iris-Setup-XXXX opens after this long with no saved network found; 0 = only when none saved / BOOT"),
    ("setup_pass", "Setup hotspot password", "none = open, or 8..63 characters"),
    ("admin_user", "Web admin user", "Login for http://192.168.4.1/ (hotspot) or http://10.42.0.1/ (car side)"),
    ("admin_pass", "Web admin password", "4..32 characters; default Iris"),
]

TCP_PORT = 2323
# Always in the port list: an S3 in USB-Ethernet mode answers here from the PC it is plugged into.
NET_ENTRY = "Iris over USB Ethernet - 10.42.0.1"


def net_target(name: str):
    """'10.42.0.1', 'host:port' or the list entry -> (host, port); None for a serial port."""
    if name == NET_ENTRY:
        return ("10.42.0.1", TCP_PORT)
    n = name.strip()
    if not n or n.upper().startswith("COM") or n.startswith("/dev/"):
        return None
    host, _, port = n.partition(":")
    if not host or not all(c.isalnum() or c in ".-" for c in host):
        return None
    return (host, int(port) if port.isdigit() else TCP_PORT)


def quote(s: str) -> str:
    """Quote an argument for the firmware tokenizer."""
    out = ['"']
    for b in s.encode("utf-8"):
        c = chr(b)
        if c in '"\\':
            out.append("\\" + c)
        elif b < 0x20 or b == 0x7F:
            out.append("\\x%02x" % b)
        elif b >= 0x80:
            out.append("\\x%02x" % b)   # keep the wire 7-bit clean
        else:
            out.append(c)
    out.append('"')
    return "".join(out)


def default_fw_dir() -> str:
    frozen = getattr(sys, "frozen", False)
    here = os.path.dirname(sys.executable if frozen else os.path.abspath(__file__))
    for cand in (os.path.join(here, "..", "out", "esp32"), os.path.join(here, "firmware")):
        if os.path.isfile(os.path.join(cand, "flash_args")):
            return os.path.normpath(cand)
    return ""


def icon_path() -> str:
    """The window icon: next to the frozen exe, or in ../assets from source."""
    base = getattr(sys, "_MEIPASS", None) or os.path.dirname(os.path.abspath(__file__))
    for cand in (os.path.join(base, "iris-icon-256.png"),
                 os.path.join(base, "..", "assets", "iris-icon-256.png")):
        if os.path.isfile(cand):
            return os.path.normpath(cand)
    return ""


# --------------------------------------------------------------------- device

class Device:
    """Link to the dongle: a serial port, or TCP 2323 for an S3 in USB-Ethernet
    mode (same @json line protocol). A reader thread feeds lines into a queue."""

    def __init__(self, events: "queue.Queue"):
        self.events = events
        self.ser = None
        self.sock = None
        self._stop = threading.Event()

    @property
    def is_open(self):
        return self.sock is not None or (self.ser is not None and self.ser.is_open)

    def open_tcp(self, host, port):
        s = socket.create_connection((host, port), timeout=4)
        s.settimeout(0.2)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock = s
        self._stop.clear()
        threading.Thread(target=self._reader, daemon=True).start()

    def open(self, port):
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = port, BAUD, 0.2
        s.dtr = False   # don't reset the board on open
        s.rts = False
        s.open()
        self.ser = s
        self._stop.clear()
        threading.Thread(target=self._reader, daemon=True).start()

    def close(self):
        self._stop.set()
        if self.sock:
            try:
                self.sock.close()
            except Exception:
                pass
        self.sock = None
        if self.ser:
            try:
                self.ser.close()
            except Exception:
                pass
        self.ser = None

    def send(self, line: str):
        if not self.is_open:
            return False
        try:
            data = (line + "\n").encode("ascii", "strict")
            if self.sock:
                self.sock.sendall(data)
            else:
                self.ser.write(data)
            return True
        except Exception as e:
            self.events.put(("error", str(e)))
            return False

    def _reader(self):
        buf = b""
        ser, sock = self.ser, self.sock
        while not self._stop.is_set():
            try:
                if sock:
                    try:
                        data = sock.recv(512)
                    except socket.timeout:
                        continue
                    if not data:
                        raise ConnectionError("closed by the dongle")
                else:
                    data = ser.read(512)
            except Exception as e:
                if not self._stop.is_set():
                    self.events.put(("error", "%s: %s" % ("tcp" if sock else "serial", e)))
                break
            if not data:
                continue
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                self.events.put(("line", line.decode("utf-8", "replace").rstrip("\r")))


# ---------------------------------------------------------------- dialogs

class NetDialog(tk.Toplevel):
    def __init__(self, parent, title, ssid="", hidden=False, ssid_locked=False):
        super().__init__(parent)
        self.title(title)
        self.resizable(False, False)
        self.transient(parent)
        self.result = None
        f = ttk.Frame(self, padding=12)
        f.pack(fill="both", expand=True)

        ttk.Label(f, text="Network name (SSID)").grid(row=0, column=0, sticky="w")
        self.ssid = tk.StringVar(value=ssid)
        e1 = ttk.Entry(f, textvariable=self.ssid, width=34)
        e1.grid(row=1, column=0, columnspan=2, sticky="we", pady=(0, 8))
        if ssid_locked:
            e1.state(["readonly"])

        ttk.Label(f, text="Password (blank for an open network)").grid(row=2, column=0, sticky="w")
        self.pw = tk.StringVar()
        self.pw_entry = ttk.Entry(f, textvariable=self.pw, width=34, show="•")
        self.pw_entry.grid(row=3, column=0, columnspan=2, sticky="we")
        self.show = tk.BooleanVar()
        ttk.Checkbutton(f, text="Show", variable=self.show,
                        command=lambda: self.pw_entry.config(show="" if self.show.get() else "•")
                        ).grid(row=4, column=0, sticky="w")
        self.hidden = tk.BooleanVar(value=hidden)
        ttk.Checkbutton(f, text="Hidden network (doesn't broadcast its name)",
                        variable=self.hidden).grid(row=5, column=0, columnspan=2, sticky="w", pady=(4, 8))

        b = ttk.Frame(f)
        b.grid(row=6, column=0, columnspan=2, sticky="e")
        ttk.Button(b, text="Cancel", command=self.destroy).pack(side="right")
        ttk.Button(b, text="Save", command=self._ok).pack(side="right", padx=6)
        self.bind("<Return>", lambda e: self._ok())
        self.bind("<Escape>", lambda e: self.destroy())
        (self.pw_entry if ssid_locked or ssid else e1).focus_set()
        self.grab_set()

    def _ok(self):
        ssid, pw = self.ssid.get(), self.pw.get()
        n = len(ssid.encode("utf-8"))
        if not 1 <= n <= 32:
            return messagebox.showerror(APP, "SSID must be 1–32 bytes.", parent=self)
        p = len(pw.encode("utf-8"))
        if p and not 8 <= p <= 64:
            return messagebox.showerror(APP, "Password must be empty or 8–64 characters.", parent=self)
        self.result = (ssid, pw, self.hidden.get())
        self.destroy()


# ------------------------------------------------------------------- app

class App(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("%s %s" % (APP, TOOL_VERSION))
        ico = icon_path()
        if ico:
            try:
                self._icon = tk.PhotoImage(file=ico)   # keep a reference
                self.iconphoto(True, self._icon)
            except tk.TclError:
                pass
        self.minsize(760, 560)
        self.events = queue.Queue()
        self.dev = Device(self.events)
        self.nets = []
        self.flashing = False
        self.settings_vars = {}
        self._poll_job = None

        self._build_ui()
        self.refresh_ports()
        self.after(50, self._pump)
        self.protocol("WM_DELETE_WINDOW", self._on_close)

    # ---------------- UI construction
    def _build_ui(self):
        top = ttk.Frame(self, padding=(10, 8))
        top.pack(fill="x")
        ttk.Label(top, text="Port").pack(side="left")
        self.port_var = tk.StringVar()
        self.port_cb = ttk.Combobox(top, textvariable=self.port_var, width=38)   # editable: an IP works too
        self.port_cb.pack(side="left", padx=6)
        ttk.Button(top, text="↻", width=3, command=self.refresh_ports).pack(side="left")
        self.conn_btn = ttk.Button(top, text="Connect", command=self.toggle_connect)
        self.conn_btn.pack(side="left", padx=6)
        self.fw_label = ttk.Label(top, text="", foreground="#555")
        self.fw_label.pack(side="right")

        # status strip
        st = ttk.LabelFrame(self, text="Status", padding=(10, 6))
        st.pack(fill="x", padx=10)
        self.state_lbl = tk.Label(st, text="not connected", font=("Segoe UI", 12, "bold"), fg="#666")
        self.state_lbl.grid(row=0, column=0, rowspan=2, sticky="w", padx=(0, 18))
        self.stat = {}
        for col, (k, label) in enumerate([("ssid", "Network"), ("rssi", "Signal"), ("ip", "IP"),
                                          ("ch", "Channel"), ("car", "Car clients"), ("up", "Uptime")]):
            ttk.Label(st, text=label, foreground="#777").grid(row=0, column=col + 1, sticky="w", padx=8)
            v = tk.StringVar(value="–")
            ttk.Label(st, textvariable=v).grid(row=1, column=col + 1, sticky="w", padx=8)
            self.stat[k] = v

        nb = ttk.Notebook(self)
        nb.pack(fill="both", expand=True, padx=10, pady=8)
        self.nb = nb
        nb.add(self._build_networks(nb), text="Networks")
        nb.add(self._build_settings(nb), text="Settings")
        nb.add(self._build_firmware(nb), text="Firmware")
        nb.add(self._build_log(nb), text="Log")

    def _build_networks(self, parent):
        f = ttk.Frame(parent, padding=8)
        ttk.Label(f, text="Known networks — tried top to bottom (top = highest priority)").pack(anchor="w")
        row = ttk.Frame(f)
        row.pack(fill="both", expand=True, pady=4)
        self.net_tv = ttk.Treeview(row, columns=("n", "ssid", "sec", "hidden", "trusted"), show="headings", height=7,
                                   selectmode="browse")
        for c, t, w in (("n", "#", 40), ("ssid", "SSID", 280), ("sec", "Security", 90), ("hidden", "Hidden", 60),
                        ("trusted", "Trusted", 60)):
            self.net_tv.heading(c, text=t)
            self.net_tv.column(c, width=w, anchor="w", stretch=(c == "ssid"))
        self.net_tv.pack(side="left", fill="both", expand=True)
        self.net_tv.tag_configure("current", font=("Segoe UI", 9, "bold"))
        btns = ttk.Frame(row)
        btns.pack(side="left", fill="y", padx=(8, 0))
        for text, cmd in (("Add…", self.add_net), ("Change password…", self.edit_net),
                          ("Move up", lambda: self.move_net(-1)), ("Move down", lambda: self.move_net(1)),
                          ("Connect now", self.connect_net), ("Trusted on/off", self.toggle_trust),
                          ("Delete", self.del_net)):
            ttk.Button(btns, text=text, command=cmd, width=18).pack(pady=2)

        sh = ttk.Frame(f)
        sh.pack(fill="x", pady=(10, 0))
        ttk.Label(sh, text="Networks in range").pack(side="left")
        self.scan_btn = ttk.Button(sh, text="Scan", command=self.scan)
        self.scan_btn.pack(side="right")
        self.scan_tv = ttk.Treeview(f, columns=("ssid", "rssi", "ch", "sec", "known"), show="headings", height=7,
                                    selectmode="browse")
        for c, t, w in (("ssid", "SSID", 260), ("rssi", "Signal", 70), ("ch", "Ch", 40),
                        ("sec", "Security", 90), ("known", "Saved", 60)):
            self.scan_tv.heading(c, text=t)
            self.scan_tv.column(c, width=w, anchor="w", stretch=(c == "ssid"))
        self.scan_tv.pack(fill="both", expand=True, pady=4)
        self.scan_tv.bind("<Double-1>", self._scan_pick)
        ttk.Label(f, text="Double-click a network in range to add it.", foreground="#777").pack(anchor="w")
        return f

    def _build_settings(self, parent):
        f = ttk.Frame(parent, padding=10)
        for r, (key, label, hint) in enumerate(SETTINGS):
            ttk.Label(f, text=label).grid(row=r, column=0, sticky="w", pady=2)
            v = tk.StringVar()
            ttk.Entry(f, textvariable=v, width=20).grid(row=r, column=1, sticky="w", padx=8)
            ttk.Label(f, text=hint, foreground="#777").grid(row=r, column=2, sticky="w")
            self.settings_vars[key] = v
        self.settings_loaded = {}
        b = ttk.Frame(f)
        b.grid(row=len(SETTINGS), column=0, columnspan=3, sticky="w", pady=(12, 0))
        ttk.Button(b, text="Save changes", command=self.save_settings).pack(side="left")
        ttk.Button(b, text="Reload", command=lambda: self.dev.send("get")).pack(side="left", padx=6)
        ttk.Button(b, text="Reboot dongle", command=self.reboot).pack(side="left", padx=(24, 0))
        return f

    def _build_firmware(self, parent):
        f = ttk.Frame(parent, padding=10)
        ttk.Label(f, text="Firmware folder (an ESP-IDF build output containing flash_args)").grid(
            row=0, column=0, columnspan=3, sticky="w")
        self.fw_dir = tk.StringVar(value=default_fw_dir())
        ttk.Entry(f, textvariable=self.fw_dir, width=70).grid(row=1, column=0, columnspan=2, sticky="we", pady=4)
        ttk.Button(f, text="Browse…", command=self._browse_fw).grid(row=1, column=2, padx=6)
        self.flash_btn = ttk.Button(f, text="Flash firmware", command=self.flash)
        self.flash_btn.grid(row=2, column=0, sticky="w", pady=(8, 0))
        ttk.Label(f, text="Saved networks and settings are kept. The tool detects the chip automatically.",
                  foreground="#777").grid(row=3, column=0, columnspan=3, sticky="w", pady=(4, 0))
        self.flash_prog = ttk.Progressbar(f, mode="indeterminate", length=300)
        self.flash_prog.grid(row=4, column=0, sticky="w", pady=8)
        ttk.Separator(f).grid(row=5, column=0, columnspan=3, sticky="we", pady=12)
        ttk.Button(f, text="Factory reset (erase networks + settings)…", command=self.factory).grid(
            row=6, column=0, sticky="w")
        f.columnconfigure(1, weight=1)
        return f

    def _build_log(self, parent):
        f = ttk.Frame(parent, padding=4)
        self.log = tk.Text(f, height=10, wrap="none", font=("Consolas", 9), state="disabled")
        sb = ttk.Scrollbar(f, command=self.log.yview)
        self.log.config(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        self.log.pack(fill="both", expand=True)
        row = ttk.Frame(f)
        row.pack(fill="x", pady=(4, 0))
        ttk.Label(row, text="Command").pack(side="left")
        self.raw_cmd = tk.StringVar()
        e = ttk.Entry(row, textvariable=self.raw_cmd)
        e.pack(side="left", fill="x", expand=True, padx=6)
        e.bind("<Return>", lambda ev: self._send_raw())
        ttk.Button(row, text="Send", command=self._send_raw).pack(side="left")
        return f

    # ---------------- helpers
    def log_line(self, text):
        self.log.config(state="normal")
        self.log.insert("end", text + "\n")
        if int(self.log.index("end-1c").split(".")[0]) > 3000:
            self.log.delete("1.0", "500.0")
        self.log.see("end")
        self.log.config(state="disabled")

    def _send_raw(self):
        line = self.raw_cmd.get().strip()
        if line and self.dev.send(line):
            self.log_line(">>> " + line)
            self.raw_cmd.set("")

    def send(self, line, log_as=None):
        if not self.dev.is_open:
            messagebox.showwarning(APP, "Connect to the dongle first.")
            return False
        self.log_line(">>> " + (log_as or line))
        return self.dev.send(line)

    def selected_net(self):
        sel = self.net_tv.selection()
        return int(sel[0]) if sel else None

    # ---------------- connection
    def refresh_ports(self):
        ports = sorted(serial.tools.list_ports.comports(), key=lambda p: p.device)
        self.port_map = {"%s — %s" % (p.device, p.description): p.device for p in ports}
        names = list(self.port_map) + [NET_ENTRY]
        self.port_cb["values"] = names
        if self.port_var.get() not in names and not net_target(self.port_var.get()):
            # prefer USB serial bridges / Espressif native USB
            pick = next((n for n in names if any(k in n for k in ("CP210", "CH34", "USB", "303A", "Espressif"))),
                        names[0])
            self.port_var.set(pick)

    def toggle_connect(self):
        if self.dev.is_open:
            self.disconnect()
        else:
            self.connect()

    def connect(self):
        name = self.port_var.get()
        port = self.port_map.get(name)
        tcp = None if port else net_target(name)
        if not port and not tcp:
            return messagebox.showwarning(APP, "Pick a serial port, or type the dongle's IP address.")
        try:
            if tcp:
                port = "%s:%d" % tcp
                self.dev.open_tcp(*tcp)
            else:
                self.dev.open(port)
        except Exception as e:
            hint = ("\n\nOver the network the dongle only answers from the car side "
                    "(the PC it is plugged into, 10.42.0.1) unless console_lan is 1.") if tcp else ""
            return messagebox.showerror(APP, "Can't open %s:\n%s%s" % (port, e, hint))
        self.conn_btn.config(text="Disconnect")
        self.log_line("--- connected to %s" % port)
        for c in ("version", "get", "list", "status"):
            self.dev.send(c)
        self._schedule_poll()

    def disconnect(self):
        if self._poll_job:
            self.after_cancel(self._poll_job)
            self._poll_job = None
        self.dev.close()
        self.conn_btn.config(text="Connect")
        self.state_lbl.config(text="not connected", fg="#666")
        self.fw_label.config(text="")
        for v in self.stat.values():
            v.set("–")
        self.log_line("--- disconnected")

    def _schedule_poll(self):
        if self.dev.is_open:
            self.dev.send("status")
            self._poll_job = self.after(STATUS_POLL_MS, self._schedule_poll)

    # ---------------- inbound
    def _pump(self):
        try:
            while True:
                kind, payload = self.events.get_nowait()
                if kind == "line":
                    self._on_line(payload)
                elif kind == "error":
                    self.log_line("!!! " + payload)
                    if self.dev.is_open and not self.flashing:
                        self.disconnect()
                elif kind == "flash":
                    self.log_line(payload)
                elif kind == "flash_done":
                    self._flash_done(*payload)
        except queue.Empty:
            pass
        self.after(50, self._pump)

    def _on_line(self, line):
        if not line.startswith("@{"):
            if line.strip():
                self.log_line(line)
            return
        try:
            msg = json.loads(line[1:])
        except ValueError:
            self.log_line(line)
            return
        if msg.get("cmd") != "status":   # status is polled; keep the log readable
            self.log_line(line)
        if "evt" in msg:
            if msg["evt"] == "state":
                self._show_status(msg)
            return
        cmd = msg.get("cmd")
        if not msg.get("ok", False):
            if cmd not in ("status",):
                messagebox.showerror(APP, "%s: %s" % (cmd, msg.get("err", "failed")))
            return
        handler = getattr(self, "_on_" + str(cmd), None)
        if handler:
            handler(msg)

    def _on_version(self, m):
        self.fw_label.config(text="firmware %s · %s · IDF %s" % (m.get("fw"), m.get("target"), m.get("idf")))

    def _on_status(self, m):
        self._show_status(m)

    def _show_status(self, m):
        state = m.get("state", "?")
        self.state_lbl.config(text=state.replace("_", " "), fg=STATE_COLORS.get(state, "#333"))
        connected = state in ("online", "connected", "no_internet")
        self.stat["ssid"].set(m.get("ssid") or "–")
        self.stat["rssi"].set("%d dBm" % m["rssi"] if connected and m.get("rssi") else "–")
        self.stat["ip"].set(m.get("ip") or "–")
        self.stat["ch"].set(str(m["ch"]) if m.get("ch") else "–")
        cc = m.get("car_clients", -1)
        self.stat["car"].set("–" if cc is None or cc < 0 else str(cc))
        up = int(m.get("uptime", 0))
        self.stat["up"].set("%dh %02dm" % (up // 3600, up // 60 % 60) if up >= 3600 else "%dm %02ds" % (up // 60, up % 60))
        cur = m.get("idx", -1) if connected or state == "connecting" else -1
        for iid in self.net_tv.get_children():
            self.net_tv.item(iid, tags=("current",) if int(iid) == cur else ())

    def _on_list(self, m):
        self.nets = m.get("nets", [])
        sel = self.selected_net()
        self.net_tv.delete(*self.net_tv.get_children())
        for n in self.nets:
            self.net_tv.insert("", "end", iid=str(n["i"]),
                               values=(n["i"] + 1, n["ssid"], "Open" if n.get("open") else "Password",
                                       "yes" if n.get("hidden") else "",
                                       "yes" if n.get("trusted") else ""))
        if sel is not None and str(sel) in self.net_tv.get_children():
            self.net_tv.selection_set(str(sel))

    def _on_scan(self, m):
        self.scan_btn.state(["!disabled"])
        self.scan_tv.delete(*self.scan_tv.get_children())
        aps = sorted(m.get("aps", []), key=lambda a: -a.get("rssi", -100))
        for k, a in enumerate(aps):
            name = a.get("ssid") or "(hidden)"
            self.scan_tv.insert("", "end", iid="s%d" % k,
                                values=(name, "%d dBm" % a.get("rssi", 0), a.get("ch", ""),
                                        AUTH.get(a.get("auth"), "?"),
                                        "#%d" % (a["known"] + 1) if a.get("known", -1) >= 0 else ""))

    def _on_get(self, m):
        s = m.get("settings", {})
        self.settings_loaded = {k: str(v) for k, v in s.items()}
        for k, v in self.settings_vars.items():
            v.set(self.settings_loaded.get(k, ""))

    def _on_set(self, m):
        if m.get("reboot"):
            self._needs_reboot = True

    def _on_add(self, m):
        self.dev.send("list")

    _on_del = _on_move = _on_clear = _on_trust = _on_add

    # ---------------- network actions
    def add_net(self, ssid="", hidden=False):
        if not self.dev.is_open:
            return messagebox.showwarning(APP, "Connect to the dongle first.")
        if len(self.nets) >= 16 and not any(n["ssid"] == ssid for n in self.nets):
            return messagebox.showerror(APP, "The list is full (16 networks).")
        d = NetDialog(self, "Add network", ssid=ssid, hidden=hidden)
        self.wait_window(d)
        if d.result:
            s, p, h = d.result
            if any(n["ssid"] == s for n in self.nets) and not messagebox.askyesno(
                    APP, "\"%s\" is already saved. Replace its password?" % s):
                return
            line = "add %s %s%s" % (quote(s), quote(p), " hidden" if h else "")
            self.send(line, log_as="add %s <password>%s" % (quote(s), " hidden" if h else ""))

    def edit_net(self):
        i = self.selected_net()
        if i is None:
            return
        n = self.nets[i]
        d = NetDialog(self, "Change password", ssid=n["ssid"], hidden=n.get("hidden"), ssid_locked=True)
        self.wait_window(d)
        if d.result:
            s, p, h = d.result
            self.send("add %s %s%s" % (quote(s), quote(p), " hidden" if h else ""),
                      log_as="add %s <password>%s" % (quote(s), " hidden" if h else ""))

    def move_net(self, delta):
        i = self.selected_net()
        if i is None:
            return
        j = i + delta
        if 0 <= j < len(self.nets) and self.send("move %d %d" % (i, j)):
            self.net_tv.selection_set(str(j))

    def toggle_trust(self):
        i = self.selected_net()
        if i is None:
            return
        n = self.nets[i]
        if n.get("trusted"):
            self.send("trust %d 0" % i)
        elif messagebox.askyesno(APP, "Trust \"%s\"?\n\nOn a trusted network, anyone on it can reach the head unit "
                                      "on the forwarded ports (fwd_ports in Settings, telnet 23 by default). "
                                      "Only trust your own networks." % n["ssid"]):
            self.send("trust %d 1" % i)

    def del_net(self):
        i = self.selected_net()
        if i is None:
            return
        if messagebox.askyesno(APP, "Remove \"%s\" from the dongle?" % self.nets[i]["ssid"]):
            self.send("del %d" % i)

    def connect_net(self):
        i = self.selected_net()
        if i is not None:
            self.send("connect %d" % i)

    def scan(self):
        if self.send("scan"):
            self.scan_btn.state(["disabled"])
            self.after(15000, lambda: self.scan_btn.state(["!disabled"]))

    def _scan_pick(self, _ev):
        sel = self.scan_tv.selection()
        if not sel:
            return
        ssid = self.scan_tv.item(sel[0], "values")[0]
        if ssid == "(hidden)":
            ssid = ""
        self.add_net(ssid=ssid, hidden=not ssid)

    # ---------------- settings
    def save_settings(self):
        if not self.dev.is_open:
            return messagebox.showwarning(APP, "Connect to the dongle first.")
        self._needs_reboot = False
        changed = [(k, v.get().strip()) for k, v in self.settings_vars.items()
                   if v.get().strip() != self.settings_loaded.get(k, "")]
        if not changed:
            return messagebox.showinfo(APP, "Nothing changed.")
        for k, v in changed:
            if not v or any(c.isspace() for c in v):
                return messagebox.showerror(APP, "%s: value can't be empty or contain spaces." % k)
        for k, v in changed:
            self.send("set %s %s" % (k, quote(v) if k == "test_ap_ssid" else v))
        self.dev.send("get")
        self.after(800, self._maybe_reboot_prompt)

    def _maybe_reboot_prompt(self):
        if getattr(self, "_needs_reboot", False) and messagebox.askyesno(
                APP, "Some changes apply after a reboot. Reboot the dongle now?"):
            self.reboot()

    def reboot(self):
        self.send("reboot")

    def factory(self):
        if messagebox.askyesno(APP, "Erase all saved networks and settings on the dongle?\n"
                                    "This can't be undone.", icon="warning"):
            self.send("factory")

    # ---------------- firmware
    def _browse_fw(self):
        d = filedialog.askdirectory(initialdir=self.fw_dir.get() or ".")
        if d:
            self.fw_dir.set(d)

    def flash(self):
        fw = self.fw_dir.get()
        fa = os.path.join(fw, "flash_args")
        if not os.path.isfile(fa):
            return messagebox.showerror(APP, "No flash_args in that folder.")
        port = self.port_map.get(self.port_var.get())
        if not port:
            if net_target(self.port_var.get()):
                return messagebox.showinfo(
                    APP, "To flash an S3 in USB-Ethernet mode: connect over the network, type "
                         "'flashmode' in the Log tab, then pick the new COM port (Espressif ROM) "
                         "here and flash.")
            return messagebox.showwarning(APP, "Pick a serial port.")
        try:
            args = self._esptool_args(fw, fa, port)
        except Exception as e:
            return messagebox.showerror(APP, "Bad flash_args: %s" % e)
        was_open = self.dev.is_open
        if was_open:
            self.disconnect()
        self.flashing = True
        self.flash_btn.state(["disabled"])
        self.flash_prog.start(12)
        self.nb.select(3)
        self.log_line("--- flashing: esptool " + " ".join(args))
        threading.Thread(target=self._flash_worker, args=(args, was_open), daemon=True).start()

    @staticmethod
    def _esptool_args(fw, fa, port):
        with open(fa) as f:
            lines = [l.split() for l in f.read().splitlines() if l.strip()]
        opts, pairs = [], []
        for parts in lines:
            if parts[0].startswith("--"):
                opts += [p.replace("_", "-") if p.startswith("--") else p for p in parts]
            else:
                addr, rel = parts
                path = os.path.join(fw, rel)
                if not os.path.isfile(path):
                    raise FileNotFoundError(rel)
                pairs += [addr, path]
        return ["--chip", "auto", "-p", port, "-b", "921600", "write-flash"] + opts + pairs

    def _flash_worker(self, args, reconnect):
        import esptool

        events = self.events

        class Sink(io.TextIOBase):
            def __init__(self):
                self.buf = ""

            def write(self, s):
                self.buf += s.replace("\r", "\n")
                while "\n" in self.buf:
                    line, self.buf = self.buf.split("\n", 1)
                    if line.strip():
                        events.put(("flash", line))
                return len(s)

        ok, err = False, ""
        sink = Sink()
        try:
            with contextlib.redirect_stdout(sink), contextlib.redirect_stderr(sink):
                esptool.main(args)
            ok = True
        except SystemExit as e:
            ok = e.code in (0, None)
            err = "" if ok else "esptool exited with %s" % e.code
        except Exception as e:
            err = str(e)
        events.put(("flash_done", (ok, err, reconnect)))

    def _flash_done(self, ok, err, reconnect):
        self.flashing = False
        self.flash_prog.stop()
        self.flash_btn.state(["!disabled"])
        if ok:
            self.log_line("--- flash OK")
            if reconnect:
                self.after(1500, self.connect)
        else:
            self.log_line("!!! flash failed: " + err)
            messagebox.showerror(APP, "Flashing failed:\n%s\n\nSee the Log tab. If the board won't respond, "
                                      "hold BOOT while plugging it in and try again." % err)

    def _on_close(self):
        self.dev.close()
        self.destroy()


def main():
    app = App()
    if "--port" in sys.argv[1:-1]:   # --port COM3 | --port 10.42.0.1 : connect on launch
        want = sys.argv[sys.argv.index("--port") + 1].upper()
        name = next((n for n, dev in app.port_map.items() if dev.upper() == want), None)
        if not name and net_target(want):
            name = want
        if name:
            app.port_var.set(name)
            app.after(200, app.connect)
    app.mainloop()


if __name__ == "__main__":
    main()
