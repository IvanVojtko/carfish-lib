#!/usr/bin/env python3
"""A scripted MirrorLink head unit (the "MirrorLink Client"), to test the phone
side without a car.

It goes through what a head unit does, in the order a VW MIB2 does it:

  [DHCP]  ask the phone for an address            (--dhcp, needs root)
  SSDP    search for a MirrorLink server          (or --url)
  UPnP    description, client profile, application list, event subscription,
          LaunchApplication, GetApplicationStatus
  [DAP]   device attestation, if the phone lists it
  VNC     RFB 3.8 with the MirrorLink extension messages: display and event
          configuration, device status, context information, a tap on the
          screen, a goodbye

and saves what the car would show as a PNG. Python 3 standard library only.

  # phone side on this machine:
  build/examples/minimal-mirrorlink/carfish-minimal-mirrorlink &
  python3 tools/fake_ml_hu.py --url http://127.0.0.1:8080/description.xml

  # over a real interface (see docs/testing.md for the veth recipe):
  python3 tools/fake_ml_hu.py --interface veth1 --dhcp

Exit status 0 when every step worked.
"""

import argparse
import fcntl
import http.client
import http.server
import re
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from html import unescape
from urllib.parse import urlparse

USER_AGENT = "QNX/6.5.0, UPnP/1.0, MiniUPnPc/1.5 carfish-fake-ml-hu"
APP_SERVER = "urn:schemas-upnp-org:service:TmApplicationServer:1"
CLIENT_PROFILE = "urn:schemas-upnp-org:service:TmClientProfile:1"
SERVER_DEVICE = "urn:schemas-upnp-org:device:TmServerDevice:1"

ENC_RAW, ENC_DESKTOP_SIZE, ENC_MIRRORLINK, ENC_CONTEXT = 0, -223, -523, -524
EXT_BYEBYE, EXT_SERVER_DISPLAY, EXT_CLIENT_DISPLAY = 0, 1, 2
EXT_SERVER_EVENT, EXT_CLIENT_EVENT = 3, 4
EXT_DEVICE_STATUS, EXT_DEVICE_STATUS_REQUEST, EXT_BLOCKING = 11, 12, 16
PIXEL_ARGB888, PIXEL_RGB565 = 1 << 0, 1 << 16


class Failure(Exception):
    pass


def say(text):
    print(text, flush=True)


# ------------------------------------------------------------------ DHCP

def _dhcp_message(kind, xid, mac, requested=None, server=None):
    packet = struct.pack("!BBBBIHH4s4s4s4s16s64s128s", 1, 1, 6, 0, xid, 0, 0, b"\0" * 4, b"\0" * 4,
                         b"\0" * 4, b"\0" * 4, mac.ljust(16, b"\0"), b"", b"")
    options = b"\x63\x82\x53\x63" + bytes([53, 1, kind])
    if requested:
        options += bytes([50, 4]) + socket.inet_aton(requested)
    if server:
        options += bytes([54, 4]) + socket.inet_aton(server)
    options += bytes([12, 10]) + b"fake-ml-hu" + bytes([55, 3, 1, 3, 6, 255])
    return (packet + options).ljust(300, b"\0")


def _dhcp_parse(data):
    if len(data) < 240 or data[236:240] != b"\x63\x82\x53\x63":
        return None
    reply = {"xid": struct.unpack("!I", data[4:8])[0], "yiaddr": socket.inet_ntoa(data[16:20]), "options": {}}
    i = 240
    while i + 1 < len(data) and data[i] != 255:
        if data[i] == 0:
            i += 1
            continue
        reply["options"][data[i]] = data[i + 2:i + 2 + data[i + 1]]
        i += 2 + data[i + 1]
    return reply


def dhcp(interface, timeout=15.0):
    """Get an address the way a real client does: no broadcast flag, so the
    answer comes to an address this interface does not have yet. That takes a
    packet socket to see it (and root)."""
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    # SIOCGIFHWADDR: the interface's hardware address.
    mac = fcntl.ioctl(tx.fileno(), 0x8927, struct.pack("256s", interface.encode()[:15]))[18:24]
    tx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    tx.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, interface.encode() + b"\0")
    tx.bind(("", 68))
    rx = socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, socket.htons(0x0800))
    rx.bind((interface, 0x0800))
    rx.settimeout(1.0)
    xid = int.from_bytes(mac[2:6], "big") ^ int(time.time())
    xid &= 0xffffffff

    def exchange(message, want):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            tx.sendto(message, ("255.255.255.255", 67))
            resend = time.monotonic() + 2
            while time.monotonic() < resend:
                try:
                    packet = rx.recv(4096)
                except socket.timeout:
                    continue
                header = (packet[0] & 0x0f) * 4
                if len(packet) < header + 8 or packet[9] != 17:
                    continue
                if struct.unpack("!H", packet[header + 2:header + 4])[0] != 68:
                    continue
                reply = _dhcp_parse(packet[header + 8:])
                if reply and reply["xid"] == xid and reply["options"].get(53, b"\0")[0] in want:
                    reply["to"] = socket.inet_ntoa(packet[16:20])
                    return reply
        raise Failure(f"no DHCP answer on {interface}")

    try:
        offer = exchange(_dhcp_message(1, xid, mac), (2,))
        server = socket.inet_ntoa(offer["options"][54])
        say(f"dhcp: offered {offer['yiaddr']} by {server} (sent to {offer['to']})")
        ack = exchange(_dhcp_message(3, xid, mac, offer["yiaddr"], server), (5, 6))
        if ack["options"][53][0] != 5:
            raise Failure("the phone refused the address it offered (DHCPNAK)")
    finally:
        tx.close()
        rx.close()
    mask = socket.inet_ntoa(ack["options"].get(1, b"\xff\xff\xff\0"))
    prefix = bin(struct.unpack("!I", socket.inet_aton(mask))[0]).count("1")
    lease = struct.unpack("!I", ack["options"].get(51, b"\0\0\0\0"))[0]
    say(f"dhcp: address {ack['yiaddr']}/{prefix}, lease {lease} s")
    subprocess.run(["ip", "addr", "replace", f"{ack['yiaddr']}/{prefix}", "dev", interface], check=True)
    subprocess.run(["ip", "link", "set", interface, "up"], check=True)
    return ack["yiaddr"]


# ------------------------------------------------------------------ SSDP

def discover(interface, local_address, timeout=10.0):
    """M-SEARCH for a MirrorLink server; returns the description URL."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
    if local_address:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(local_address))
        sock.bind((local_address, 0))
    elif interface:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, interface.encode() + b"\0")
    sock.settimeout(1.0)
    search = ("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
              f"ST: {SERVER_DEVICE}\r\n\r\n").encode()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        sock.sendto(search, ("239.255.255.250", 1900))
        try:
            data, sender = sock.recvfrom(4096)
        except socket.timeout:
            continue
        text = data.decode("utf-8", "replace")
        location = re.search(r"(?im)^LOCATION:\s*(\S+)", text)
        st = re.search(r"(?im)^ST:\s*(\S+)", text)
        if text.startswith("HTTP/1.1 200") and location and st and st.group(1) == SERVER_DEVICE:
            usn = re.search(r"(?im)^USN:\s*(\S+)", text)
            say(f"ssdp: {sender[0]} answered: {location.group(1)} ({usn.group(1) if usn else 'no USN'})")
            sock.close()
            return location.group(1)
    sock.close()
    raise Failure("no MirrorLink server answered the SSDP search")


# ------------------------------------------------------------------ UPnP

class Upnp:
    def __init__(self, description_url):
        url = urlparse(description_url)
        self.host, self.port = url.hostname, url.port or 80
        self.description_path = url.path or "/"
        self.base = ""
        self.notifications = []

    def request(self, method, path, body=b"", headers=None):
        connection = http.client.HTTPConnection(self.host, self.port, timeout=10)
        all_headers = {"User-Agent": USER_AGENT}
        all_headers.update(headers or {})
        connection.request(method, path, body=body, headers=all_headers)
        response = connection.getresponse()
        data = response.read()
        result = response.status, {k.lower(): v for k, v in response.getheaders()}, data
        connection.close()
        return result

    def path(self, relative):
        # URLBase plus the service URL, slashes and all: "//ctrl/...".
        return self.base + relative

    def soap(self, service, action, arguments=""):
        name = service.split(":")[-2]
        body = ('<?xml version="1.0"?>\r\n<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
                's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
                f'<u:{action} xmlns:u="{service}">{arguments}</u:{action}></s:Body></s:Envelope>\r\n')
        status, _, data = self.request("POST", self.path(f"/ctrl/{name}"), body.encode(),
                                       {"Content-Type": "text/xml", "SOAPAction": f'"{service}#{action}"'})
        text = data.decode("utf-8", "replace")
        if status != 200:
            code = re.search(r"<errorCode>(\d+)</errorCode>", text)
            raise Failure(f"{action}: HTTP {status}, UPnP error {code.group(1) if code else '?'}")
        return text

    @staticmethod
    def argument(text, name):
        match = re.search(rf"<{name}>(.*?)</{name}>", text, re.S)
        return unescape(match.group(1)) if match else ""


class _Notify(http.server.BaseHTTPRequestHandler):
    def do_NOTIFY(self):  # noqa: N802
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0)).decode("utf-8", "replace")
        self.server.upnp.notifications.append((self.headers.get("SEQ"), body))
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):
        pass


CAR_PROFILE = ("<clientProfile><clientID>CARFISH_FAKE_HU</clientID><manufacturer>carfish-lib</manufacturer>"
               "<modelName>fake_ml_hu</modelName><modelNumber>1</modelNumber><iconPreference>"
               "<mimetype>image/png</mimetype><width>100</width><height>100</height><depth>24</depth>"
               "</iconPreference><rtpStreaming><payloadType>98,99</payloadType><audioIPL>4800</audioIPL>"
               "<audioMPL>9600</audioMPL></rtpStreaming></clientProfile>")


def escape(text):
    return text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def upnp_round(upnp, local_address, wanted_app):
    """One round of the car's sequence. Returns (application id, AppURI)."""
    status, _, data = upnp.request("GET", upnp.description_path)
    if status != 200:
        raise Failure(f"description: HTTP {status}")
    description = data.decode("utf-8", "replace")
    if SERVER_DEVICE not in description:
        raise Failure("the description is not a TmServerDevice")
    name = re.search(r"<friendlyName>(.*?)</friendlyName>", description)
    version = re.search(r"<X_mirrorLinkVersion[^>]*>.*?<majorVersion>(\d+)</majorVersion>.*?<minorVersion>(\d+)", description, re.S)
    say(f"upnp: \"{unescape(name.group(1)) if name else '?'}\", MirrorLink "
        f"{version.group(1) + '.' + version.group(2) if version else '1.0 (no version stated)'}")
    base = re.search(r"<URLBase>(.*?)</URLBase>", description)
    upnp.base = urlparse(base.group(1)).path if base else ""
    for scpd in re.findall(r"<SCPDURL>(.*?)</SCPDURL>", description):
        status, _, data = upnp.request("GET", upnp.path(scpd))
        if status != 200 or b"<scpd" not in data:
            raise Failure(f"service description {scpd}: HTTP {status}")

    upnp.soap(CLIENT_PROFILE, "GetClientProfile", "<ProfileID>0</ProfileID>")
    result = Upnp.argument(upnp.soap(CLIENT_PROFILE, "SetClientProfile",
                                     f"<ProfileID>0</ProfileID><ClientProfile>{escape(CAR_PROFILE)}</ClientProfile>"),
                           "ResultProfile")
    if not result.startswith("<clientProfile>"):
        raise Failure(f"SetClientProfile did not return the profile: {result[:60]!r}")

    listing = Upnp.argument(upnp.soap(APP_SERVER, "GetApplicationList",
                                      "<AppListingFilter>*</AppListingFilter><ProfileID>0</ProfileID>"), "AppListing")
    apps = []
    for app in re.findall(r"<app>(.*?)</app>", listing, re.S):
        def field(tag, text=app):
            match = re.search(rf"<{tag}>(.*?)</{tag}>", text, re.S)
            return unescape(match.group(1)) if match else ""
        apps.append({"id": field("appID"), "name": field("name"), "protocol": field("protocolID"),
                     "category": field("appCategory")})
    if not apps:
        raise Failure("the application list is empty")
    say("upnp: applications: " + ", ".join(f"{a['id']} {a['name']} ({a['protocol']})" for a in apps))

    server = http.server.ThreadingHTTPServer((local_address, 0), _Notify)
    server.upnp = upnp
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        before = len(upnp.notifications)
        status, headers, _ = upnp.request("SUBSCRIBE", upnp.path("/evt/TmApplicationServer"), headers={
            "CALLBACK": f"<http://{local_address}:{server.server_address[1]}/>", "NT": "upnp:event",
            "TIMEOUT": "Second-1800"})
        if status != 200 or "sid" not in headers:
            raise Failure(f"SUBSCRIBE: HTTP {status}")

        if any(a["protocol"] == "DAP" for a in apps):
            attestation(upnp, next(a["id"] for a in apps if a["protocol"] == "DAP"))

        vnc_apps = [a for a in apps if a["protocol"] == "VNC"]
        if not vnc_apps:
            raise Failure("no VNC application in the list")
        if wanted_app:
            app = next((a for a in vnc_apps if int(a["id"], 16) == int(wanted_app, 16)), None)
            if app is None:
                raise Failure(f"application {wanted_app} is not in the list")
        else:
            # A user picks an application; the stand-alone server is the fallback.
            app = next((a for a in vnc_apps if a["category"].upper() != "0XF0000001"), vnc_apps[0])
        uri = Upnp.argument(upnp.soap(APP_SERVER, "LaunchApplication",
                                      f"<AppID>{app['id']}</AppID><ProfileID>0</ProfileID>"), "AppURI")
        say(f"upnp: launched {app['id']} \"{app['name']}\": {uri}")
        short = hex(int(app["id"], 16))  # "0x2": by value, not by spelling
        state = Upnp.argument(upnp.soap(APP_SERVER, "GetApplicationStatus", f"<AppID>{short}</AppID>"), "AppStatus")
        if "Foreground" not in state or f"<appID>{short}</appID>" not in state:
            raise Failure(f"the launched application is not in the foreground: {state}")
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline and len(upnp.notifications) - before < 2:
            time.sleep(0.05)
        events = upnp.notifications[before:]
        if len(events) < 2 or events[0][0] != "0" or "AppStatusUpdate" not in events[-1][1]:
            raise Failure(f"expected the initial event and a status event, got {events}")
        say(f"upnp: {len(events)} events received (SEQ {', '.join(e[0] for e in events)})")
        return app["id"], uri
    finally:
        server.shutdown()
        server.server_close()


def attestation(upnp, app_id):
    uri = Upnp.argument(upnp.soap(APP_SERVER, "LaunchApplication", f"<AppID>{app_id}</AppID><ProfileID>0</ProfileID>"),
                        "AppURI")
    match = re.match(r"(?i)dap://([^:/]+):(\d+)", uri)
    if not match:
        raise Failure(f"attestation launch returned {uri!r}")
    with socket.create_connection((match.group(1), int(match.group(2))), timeout=10) as sock:
        sock.sendall(b"<attestationRequest><version><majorVersion>1</majorVersion><minorVersion>1</minorVersion>"
                     b"</version><trustRoot>ZmFrZQ==</trustRoot><nonce>ZmFrZS1ub25jZQ==</nonce>"
                     b"<componentID>*</componentID></attestationRequest>")
        reply = sock.recv(65536).decode("utf-8", "replace")
    result = re.search(r"<result>(\d+)</result>", reply)
    say(f"dap: result {result.group(1) if result else '?'} (0 = attested; anything else: the phone is uncertified)")


# ------------------------------------------------------------------- VNC

class Vnc:
    def __init__(self, uri):
        match = re.match(r"(?i)vnc://([^:/]+):(\d+)", uri)
        if not match:
            raise Failure(f"not a VNC URI: {uri!r}")
        self.sock = socket.create_connection((match.group(1), int(match.group(2))), timeout=10)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.width = self.height = 0
        self.bytes_per_pixel = 2
        self.pixels = b""
        self.context = None
        self.status = None

    def read(self, count):
        data = bytearray()
        while len(data) < count:
            chunk = self.sock.recv(count - len(data))
            if not chunk:
                raise Failure("the phone closed the VNC connection")
            data += chunk
        return bytes(data)

    def extension(self, kind, payload=b""):
        self.sock.sendall(struct.pack("!BBH", 128, kind, len(payload)) + payload)

    def read_extension(self, want):
        """The next message must be this extension message."""
        if self.read(1)[0] != 128:
            raise Failure(f"expected MirrorLink extension message {want}")
        kind, length = struct.unpack("!BH", self.read(3))
        payload = self.read(length)
        if kind != want:
            raise Failure(f"expected MirrorLink extension message {want}, got {kind}")
        return payload

    def open(self, rgb565=True):
        version = self.read(12)
        if not version.startswith(b"RFB 003.008"):
            raise Failure(f"the phone speaks {version!r}, not RFB 3.8")
        self.sock.sendall(b"RFB 003.008\n")
        types = self.read(self.read(1)[0])
        if 1 not in types:
            raise Failure(f"security type None is not offered: {list(types)}")
        self.sock.sendall(b"\x01")
        if struct.unpack("!I", self.read(4))[0] != 0:
            raise Failure("the security handshake failed")
        self.sock.sendall(b"\x01")  # shared
        self.width, self.height = struct.unpack("!HH", self.read(4))
        self.read(16)
        name = self.read(struct.unpack("!I", self.read(4))[0]).decode("utf-8", "replace")
        say(f"vnc: \"{name}\", {self.width}x{self.height}")

        # Everything the client takes in one SetEncodings, before the first request.
        encodings = (ENC_RAW, ENC_MIRRORLINK, ENC_CONTEXT, ENC_DESKTOP_SIZE)
        self.sock.sendall(struct.pack(f"!BxH{len(encodings)}i", 2, len(encodings), *encodings))
        major, minor, _config, _w, _h, formats = struct.unpack("!BBHHHI", self.read_extension(EXT_SERVER_DISPLAY)[:12])
        wanted = PIXEL_RGB565 if rgb565 else PIXEL_ARGB888
        if not formats & wanted:
            raise Failure(f"the phone does not offer the pixel format (0x{formats:08x})")
        self.extension(EXT_CLIENT_DISPLAY, struct.pack("!BBHHHHHHII", min(major, 1), min(minor, 1) if major == 1 else 0,
                                                       0, self.width, self.height, 155, 93, 0, wanted, 0))
        events = self.read_extension(EXT_SERVER_EVENT)
        knob, device, media, _keys, pointer = struct.unpack("!IIIII", events[8:28])
        say(f"vnc: MirrorLink {major}.{minor}; the phone takes knob keys 0x{knob:x}, device keys 0x{device:x}, "
            f"multimedia keys 0x{media:x}, pointer events: {'yes' if pointer & 1 else 'no'}, "
            f"touch events: {'yes' if pointer & 2 else 'no'}")
        if not pointer & 1:
            raise Failure("a MirrorLink server must take pointer events")
        # German keyboard, knob shifts, the back key, pointer events with button 1.
        self.extension(EXT_CLIENT_EVENT, struct.pack("!2s2s2s2sIIIII", b"de", b"DE", b"de", b"DE", 0x8b, 1 << 0x0c, 0, 0, 0x101))
        # Parked: driver distraction avoidance off.
        self.extension(EXT_DEVICE_STATUS_REQUEST, struct.pack("!I", 2 << 16))
        self.status = struct.unpack("!I", self.read_extension(EXT_DEVICE_STATUS)[:4])[0]
        if (self.status >> 16) & 3 != 2:
            raise Failure(f"the phone did not follow the driving mode (device status 0x{self.status:08x})")
        if rgb565:
            self.bytes_per_pixel = 2
            pixel_format = struct.pack("!BBBBHHHBBB3x", 16, 16, 0, 1, 31, 63, 31, 11, 5, 0)
        else:
            self.bytes_per_pixel = 4
            pixel_format = struct.pack("!BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
        self.sock.sendall(b"\x00\x00\x00\x00" + pixel_format)
        self.pixels = bytearray(self.width * self.height * self.bytes_per_pixel)

    def request(self, incremental):
        self.sock.sendall(struct.pack("!BBHHHH", 3, 1 if incremental else 0, 0, 0, self.width, self.height))

    def read_update(self):
        """One FramebufferUpdate; returns the number of pixel bytes it carried."""
        kind = self.read(1)[0]
        while kind == 128:  # extension messages may come in between
            _ext, length = struct.unpack("!BH", self.read(3))
            self.read(length)
            kind = self.read(1)[0]
        if kind != 0:
            raise Failure(f"unexpected VNC message type {kind} from the phone")
        received = 0
        for _ in range(struct.unpack("!xH", self.read(3))[0]):
            x, y, w, h, encoding = struct.unpack("!HHHHi", self.read(12))
            if encoding == ENC_CONTEXT:
                app, trust, _trust, category, content, _rules = struct.unpack("!IHHIII", self.read(20))
                self.context = (app, trust, category, content)
            elif encoding == ENC_DESKTOP_SIZE:
                self.width, self.height = w, h
                self.pixels = bytearray(w * h * self.bytes_per_pixel)
            elif encoding == ENC_RAW:
                if x + w > self.width or y + h > self.height:
                    raise Failure(f"rectangle {x},{y} {w}x{h} outside the framebuffer")
                data = self.read(w * h * self.bytes_per_pixel)
                row = w * self.bytes_per_pixel
                for line in range(h):
                    start = ((y + line) * self.width + x) * self.bytes_per_pixel
                    self.pixels[start:start + row] = data[line * row:(line + 1) * row]
                received += len(data)
            else:
                raise Failure(f"the phone used an encoding it was not offered: {encoding}")
        return received

    def tap(self, x, y):
        self.sock.sendall(struct.pack("!BBHH", 5, 1, x, y) + struct.pack("!BBHH", 5, 0, x, y))

    def key(self, keysym):
        self.sock.sendall(struct.pack("!BBxxI", 4, 1, keysym) + struct.pack("!BBxxI", 4, 0, keysym))

    def goodbye(self):
        self.extension(EXT_BYEBYE)
        self.sock.settimeout(5)
        try:
            while True:
                kind = self.read(1)[0]
                if kind == 128:
                    ext, length = struct.unpack("!BH", self.read(3))
                    self.read(length)
                    if ext == EXT_BYEBYE:
                        return True
                elif kind == 0:  # an update that was already on its way
                    self.sock.settimeout(5)
                    for _ in range(struct.unpack("!xH", self.read(3))[0]):
                        _x, _y, w, h, encoding = struct.unpack("!HHHHi", self.read(12))
                        self.read(20 if encoding == ENC_CONTEXT else w * h * self.bytes_per_pixel if encoding == ENC_RAW else 0)
                else:
                    return False
        except (Failure, OSError):
            return False

    def save_png(self, path):
        rows = bytearray()
        if self.bytes_per_pixel == 2:
            values = struct.unpack(f"<{self.width * self.height}H", bytes(self.pixels))
            for y in range(self.height):
                rows.append(0)
                for v in values[y * self.width:(y + 1) * self.width]:
                    rows += bytes((((v >> 11) & 31) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31))
        else:
            for y in range(self.height):
                rows.append(0)
                line = self.pixels[y * self.width * 4:(y + 1) * self.width * 4]
                for i in range(0, len(line), 4):
                    rows += bytes((line[i + 2], line[i + 1], line[i]))

        def chunk(kind, data):
            return struct.pack("!I", len(data)) + kind + data + struct.pack("!I", zlib.crc32(kind + data) & 0xffffffff)

        with open(path, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack("!IIBBBBB", self.width, self.height, 8, 2, 0, 0, 0))
                    + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def vnc_session(uri, app_id, args):
    vnc = Vnc(uri)
    try:
        vnc.open(rgb565=args.pixels == "rgb565")
        vnc.request(False)
        vnc.read_update()
        if vnc.context is None:
            raise Failure("the first update carried no context information")
        app, trust, category, _content = vnc.context
        say(f"vnc: first picture; context: application 0x{app:x}, trust 0x{trust:04x}, category 0x{category:08x}")
        if app != int(app_id, 16):
            say(f"vnc: note: the context names application 0x{app:x}, the launched one is {app_id}")

        # A tap in the middle, the back key, then follow the picture for a while.
        vnc.tap(vnc.width // 2, vnc.height // 2)
        vnc.key(0x3000020c)
        updates = received = 0
        started = time.monotonic()
        vnc.sock.settimeout(max(2.0, args.seconds))
        while time.monotonic() - started < args.seconds:
            vnc.request(True)
            try:
                received += vnc.read_update()
            except socket.timeout:
                break  # nothing changes on the phone's screen: that is allowed
            updates += 1
        elapsed = max(time.monotonic() - started, 0.001)
        say(f"vnc: {updates} incremental updates in {elapsed:.1f} s ({updates / elapsed:.1f}/s, {received // 1024} kB)")
        vnc.sock.settimeout(10)
        vnc.request(False)
        vnc.read_update()
        vnc.save_png(args.screenshot)
        say(f"vnc: saved what the car would show: {args.screenshot}")
        if not vnc.goodbye():
            raise Failure("the phone did not answer the goodbye (ByeBye)")
        say("vnc: goodbye answered")
    finally:
        vnc.sock.close()


# ------------------------------------------------------------------ main

def local_address_towards(host):
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.connect((host, 9))
        return probe.getsockname()[0]
    finally:
        probe.close()


def main():
    parser = argparse.ArgumentParser(description="A scripted MirrorLink head unit for testing the phone side.")
    parser.add_argument("--url", help="the phone's device description (skips the SSDP search)")
    parser.add_argument("--interface", help="network interface towards the phone (for --dhcp and the SSDP search)")
    parser.add_argument("--dhcp", action="store_true", help="first get an address from the phone (root, needs --interface)")
    parser.add_argument("--app", help="application id to launch (default: the first application, else the VNC server)")
    parser.add_argument("--rounds", type=int, default=1, help="run the UPnP sequence this often, as cars that loop do")
    parser.add_argument("--seconds", type=float, default=2.0, help="how long to follow the picture")
    parser.add_argument("--pixels", choices=("rgb565", "argb888"), default="rgb565")
    parser.add_argument("--no-vnc", action="store_true", help="stop after the UPnP sequence")
    parser.add_argument("--screenshot", default="ml-screen.png")
    args = parser.parse_args()
    try:
        address = None
        if args.dhcp:
            if not args.interface:
                parser.error("--dhcp needs --interface")
            address = dhcp(args.interface)
        url = args.url or discover(args.interface, address)
        upnp = Upnp(url)
        local = address or local_address_towards(upnp.host)
        for number in range(args.rounds):
            if args.rounds > 1:
                say(f"round {number + 1} of {args.rounds}")
            app_id, uri = upnp_round(upnp, local, args.app)
        if not args.no_vnc:
            vnc_session(uri, app_id, args)
    except (Failure, OSError, subprocess.SubprocessError) as problem:
        print(f"FAILED: {problem}", file=sys.stderr)
        return 1
    say("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
