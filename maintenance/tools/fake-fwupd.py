#!/usr/bin/env python3
"""A stand-in fwupd daemon, to exercise firmware updates without touching hardware.

Run it on a private bus and point DBUS_SYSTEM_BUS_ADDRESS at that bus for the program under test.
The argument picks what happens: ok, fde, detach, replug, battery, denied, fail, empty, old (the update is only known
once the list of releases is refreshed) or unreachable (and it cannot be).
"""
import gzip
import hashlib
import http.server
import json
import os
import sys
import threading
import time

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

MODE = sys.argv[1] if len(sys.argv) > 1 else "ok"
DEVICE = "0123456789abcdef0123456789abcdef01234567"
PATH, NAME = "/", "org.freedesktop.fwupd"
UPDATABLE, REQUIRE_AC, SUPPORTED, AFFECTS_FDE = 1 << 1, 1 << 3, 1 << 5, 1 << 45
CAB = b"not really a cabinet"
SIGNATURE = gzip.compress(
    json.dumps(
        {
            "JcatVersionMajor": 0,
            "JcatVersionMinor": 1,
            "Items": [{"Id": "meta.xml", "Blobs": [{"Kind": 1, "Flags": 1, "Data": hashlib.sha256(CAB).hexdigest()}]}],
        }
    ).encode()
)

XML = """<node><interface name="org.freedesktop.fwupd">
<method name="GetDevices"><arg type="aa{sv}" direction="out"/></method>
<method name="GetUpgrades"><arg type="s" direction="in"/><arg type="aa{sv}" direction="out"/></method>
<method name="GetRemotes"><arg type="aa{sv}" direction="out"/></method>
<method name="UpdateMetadata"><arg type="s" direction="in"/><arg type="h" direction="in"/><arg type="h" direction="in"/></method>
<method name="SetHints"><arg type="a{ss}" direction="in"/></method>
<method name="SetFeatureFlags"><arg type="t" direction="in"/></method>
<method name="Install"><arg type="s" direction="in"/><arg type="h" direction="in"/><arg type="a{sv}" direction="in"/></method>
<signal name="DeviceRequest"><arg type="a{sv}"/></signal>
<property name="DaemonVersion" type="s" access="read"/>
<property name="Status" type="u" access="read"/>
<property name="Percentage" type="u" access="read"/>
<property name="Tainted" type="b" access="read"/>
<property name="Interactive" type="b" access="read"/>
<property name="OnlyTrusted" type="b" access="read"/>
<property name="BatteryLevel" type="u" access="read"/>
<property name="BatteryThreshold" type="u" access="read"/>
<property name="HostProduct" type="s" access="read"/>
</interface></node>"""

version = "3.04"
refreshed = MODE not in ("old", "unreachable")
props = {
    "DaemonVersion": GLib.Variant("s", "2.1.10"),
    "Status": GLib.Variant("u", 1),
    "Percentage": GLib.Variant("u", 0),
    "Tainted": GLib.Variant("b", False),
    "Interactive": GLib.Variant("b", False),
    "OnlyTrusted": GLib.Variant("b", True),
    "BatteryLevel": GLib.Variant("u", 80),
    "BatteryThreshold": GLib.Variant("u", 10),
    "HostProduct": GLib.Variant("s", "Fake"),
}


class Cab(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = SIGNATURE if self.path.endswith(".jcat") else CAB
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


server = http.server.HTTPServer(("127.0.0.1", 0), Cab)
threading.Thread(target=server.serve_forever, daemon=True).start()


def device():
    flags = UPDATABLE | REQUIRE_AC | SUPPORTED | (AFFECTS_FDE if MODE == "fde" else 0)
    return {
        "DeviceId": GLib.Variant("s", DEVICE),
        "Name": GLib.Variant("s", "System Firmware"),
        "Plugin": GLib.Variant("s", "test"),
        "Version": GLib.Variant("s", version),
        "Flags": GLib.Variant("t", flags),
    }


def release():
    out = {
        "Version": GLib.Variant("s", "3.05"),
        "Summary": GLib.Variant("s", "Laptop firmware"),
        "Description": GLib.Variant("s", "<p>Fixes sleep.</p><ul><li>Security fixes</li></ul>"),
        "RemoteId": GLib.Variant("s", "fake"),
        "Locations": GLib.Variant("as", [f"http://127.0.0.1:{server.server_port}/fw.cab"]),
        "Checksum": GLib.Variant("s", hashlib.sha256(CAB).hexdigest()),
        "Size": GLib.Variant("t", len(CAB)),
    }
    if MODE == "detach":
        out["DetachCaption"] = GLib.Variant("s", "<p>Hold the two side buttons, then plug the mouse in.</p>")
    return out


def set_props(bus, **changed):
    changed = {k: GLib.Variant("u", v) for k, v in changed.items()}
    props.update(changed)
    bus.emit_signal(
        None,
        PATH,
        "org.freedesktop.DBus.Properties",
        "PropertiesChanged",
        GLib.Variant("(sa{sv}as)", (NAME, changed, [])),
    )


def request(bus, kind, message):
    body = {
        "AppstreamId": GLib.Variant("s", "org.freedesktop.fwupd.replug-install"),
        "RequestKind": GLib.Variant("u", kind),
        "DeviceId": GLib.Variant("s", DEVICE),
        "UpdateMessage": GLib.Variant("s", message),
    }
    bus.emit_signal(None, PATH, NAME, "DeviceRequest", GLib.Variant("(a{sv})", (body,)))


def install(bus, call):
    errors = {
        "battery": ("AcPowerRequired", "Cannot install update without external power unless forced"),
        "denied": ("AuthFailed", "Failed to obtain auth"),
        "fail": ("Write", "failed to write block 12: device went away"),
    }
    if MODE in errors:
        name, text = errors[MODE]
        call.return_dbus_error(f"{NAME}.{name}", text)
        return

    percent = 0

    def tick():
        global version
        nonlocal percent
        percent += 10
        if percent == 50 and MODE == "replug":
            request(bus, 2, "Unplug the device and plug it in again.")
        if percent <= 100:
            set_props(bus, Status=5, Percentage=percent)
            return True
        version = "3.05"
        request(bus, 1, "Unplug the power cable for ten seconds.") if MODE == "replug" else None
        set_props(bus, Status=1, Percentage=0)
        call.return_value(None)
        return False

    GLib.timeout_add(int(os.environ.get("FAKE_TICK", "60")), tick)


def on_call(bus, sender, path, interface, method, args, call):
    global refreshed
    print(method, flush=True)
    if method == "GetDevices" and MODE == "empty":
        call.return_dbus_error(f"{NAME}.NothingToDo", "No detected devices")
    elif method == "GetDevices":
        call.return_value(GLib.Variant("(aa{sv})", ([device()],)))
    elif method == "GetUpgrades":
        if version == "3.05" or not refreshed:
            call.return_dbus_error(f"{NAME}.NothingToDo", "No upgrades")
        else:
            call.return_value(GLib.Variant("(aa{sv})", ([release()],)))
    elif method == "GetRemotes":
        remote = {
            "RemoteId": GLib.Variant("s", "fake"),
            "Type": GLib.Variant("u", 1),
            "Enabled": GLib.Variant("b", True),
            "Flags": GLib.Variant("t", 1),
            "ModificationTime": GLib.Variant("t", int(time.time()) if refreshed else 1_000_000_000),
            "RefreshInterval": GLib.Variant("t", 86400),
            "Uri": GLib.Variant("s", f"http://127.0.0.1:{1 if MODE == 'unreachable' else server.server_port}/meta.xml"),
        }
        call.return_value(GLib.Variant("(aa{sv})", ([remote],)))
    elif method == "UpdateMetadata":
        refreshed = True
        call.return_value(None)
    elif method == "Install":
        install(bus, call)
    else:
        call.return_value(None)


def on_bus(bus, _name):
    node = Gio.DBusNodeInfo.new_for_xml(XML)
    bus.register_object(PATH, node.interfaces[0], on_call, lambda b, s, p, i, name: props[name], None)


Gio.bus_own_name(Gio.BusType.SYSTEM, NAME, Gio.BusNameOwnerFlags.NONE, on_bus, None, lambda *a: sys.exit("no name"))
GLib.MainLoop().run()
