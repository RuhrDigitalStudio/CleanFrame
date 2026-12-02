#!/usr/bin/env python3
"""Read one explicitly addressed Sonos Beam; never discover or modify devices.

Only device_description, GetZoneInfo, GetVolume and GetMute are allowed. Output
deliberately excludes address, room, serial, MAC, UUID and transport metadata.
Format codes follow SoCo. An eARC-only input format is indirect evidence from
the receiver. The negotiated HDMI link state itself is never queried here.
Uses Python's standard library; HTTP redirects and proxies are never followed.
SPDX-License-Identifier: MIT
"""
import argparse
from datetime import datetime, timezone
import http.client
import ipaddress
import json
import os
from pathlib import Path
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

DESCRIPTION = "/xml/device_description.xml"
DEVICE_NS = "urn:schemas-upnp-org:device-1-0"
SOAP_NS = "http://schemas.xmlsoap.org/soap/envelope/"
DEVICE_SERVICE = "urn:schemas-upnp-org:service:DeviceProperties:1"
RENDER_SERVICE = "urn:schemas-upnp-org:service:RenderingControl:1"
READ_ACTIONS = {
    "GetZoneInfo": (DEVICE_SERVICE, "/DeviceProperties/Control", ""),
    "GetVolume": (RENDER_SERVICE, "/MediaRenderer/RenderingControl/Control",
                  "<InstanceID>0</InstanceID><Channel>Master</Channel>"),
    "GetMute": (RENDER_SERVICE, "/MediaRenderer/RenderingControl/Control",
                "<InstanceID>0</InstanceID><Channel>Master</Channel>"),
}
# HTAudioIn values published by SoCo. Avoid inferring channels or codec via
# bit masks, since new or unknown values may have different meanings.
FORMATS = {
    0: "No input connected", 2: "Stereo", 7: "Dolby 2.0", 18: "Dolby 5.1",
    21: "No input", 22: "No audio", 59: "Dolby Atmos (DD+)",
    61: "Dolby Atmos (TrueHD)", 63: "Dolby Atmos (MAT 2.0)",
    33554434: "PCM 2.0", 33554454: "PCM 2.0 no audio", 33554488: "Dolby 2.0",
    33554490: "Dolby Digital Plus 2.0", 33554492: "Dolby TrueHD 2.0",
    33554494: "Dolby Multichannel PCM 2.0", 84934658: "Multichannel PCM 5.1",
    84934713: "Dolby 5.1", 84934714: "Dolby Digital Plus 5.1",
    84934716: "Dolby TrueHD 5.1", 84934718: "Dolby Multichannel PCM 5.1",
    84934721: "DTS 5.1", 118489090: "Multichannel PCM 7.1",
    118489146: "Dolby Digital Plus 7.1", 118489148: "Dolby TrueHD 7.1",
}
# Sonos identifies MAT, TrueHD and multichannel PCM as requiring eARC.
# Keep stereo, DD+, their Atmos variants on DD+, and unknown codes inconclusive.
EARC_FORMAT_CODES = frozenset((61, 63, 33554492, 33554494, 84934658,
                               84934716, 84934718, 118489090, 118489148))
MAX_BODY = 262144
OUTPUT = Path(__file__).resolve().parents[1] / "out" / "sonos-status.json"


class ProbeError(Exception):
    """Only a fixed non-sensitive code crosses the CLI/output boundary."""


def address(value):
    try:
        ip = ipaddress.IPv4Address(value)
    except (ValueError, TypeError):
        raise ProbeError("invalid_single_ipv4") from None
    if not ip.is_private or ip.is_loopback or ip.is_multicast or ip.is_unspecified or ip.is_reserved:
        raise ProbeError("local_unicast_ipv4_required")
    return str(ip)


def parse_xml(data):
    if len(data) > MAX_BODY or b"<!DOCTYPE" in data.upper() or b"<!ENTITY" in data.upper():
        raise ProbeError("xml_rejected")
    try:
        return ET.fromstring(data)
    except ET.ParseError:
        raise ProbeError("invalid_xml") from None


def verify_description(data):
    root = parse_xml(data)
    device = root.find("{%s}device" % DEVICE_NS)
    if device is None:
        raise ProbeError("invalid_device_description")
    manufacturer = device.findtext("{%s}manufacturer" % DEVICE_NS, "").strip().lower()
    model = device.findtext("{%s}modelName" % DEVICE_NS, "").strip()
    if not manufacturer.startswith("sonos") or model not in {
        "Sonos Beam", "Sonos Beam (Gen 2)", "Beam", "Beam (Gen 2)"
    }:
        raise ProbeError("not_sonos_beam")
    # Validate advertised services but never navigate to arbitrary supplied URLs.
    services = {}
    for service in device.iter("{%s}service" % DEVICE_NS):
        kind = service.findtext("{%s}serviceType" % DEVICE_NS, "")
        path = service.findtext("{%s}controlURL" % DEVICE_NS, "")
        if kind in (DEVICE_SERVICE, RENDER_SERVICE):
            if kind in services and services[kind] != path:
                raise ProbeError("ambiguous_service")
            services[kind] = path
    for kind, path, _ in READ_ACTIONS.values():
        if services.get(kind) != path:
            raise ProbeError("unexpected_service_path")
    number = device.findtext("{%s}modelNumber" % DEVICE_NS, "").strip()
    return number if number in {"S14", "S31"} else None


def http_read(ip, path, body=None, action=None, timeout=3.0):
    ip = address(ip)
    if body is None:
        if path != DESCRIPTION or action is not None:
            raise ProbeError("request_not_allowed")
        method, headers = "GET", {}
    else:
        spec = READ_ACTIONS.get(action)
        if spec is None or path != spec[1] or body != soap_body(action):
            raise ProbeError("request_not_allowed")
        method = "POST"
        headers = {"Content-Type": 'text/xml; charset="utf-8"',
                   "SOAPAction": '"%s#%s"' % (spec[0], action)}
    # HTTPConnection does not support proxy environment variables, discovery or
    # automatic redirects. Literal validated IPv4, fixed port and fixed paths.
    connection = http.client.HTTPConnection(ip, 1400, timeout=timeout)
    try:
        connection.request(method, path, body=body, headers=headers)
        reply = connection.getresponse()
        if 300 <= reply.status < 400:
            raise ProbeError("redirect_rejected")
        if reply.status != 200:
            raise ProbeError("http_request_failed")
        data = reply.read(MAX_BODY + 1)
        if len(data) > MAX_BODY:
            raise ProbeError("response_too_large")
        return data
    finally:
        connection.close()


def soap_body(action):
    spec = READ_ACTIONS.get(action)
    if spec is None:
        raise ProbeError("action_not_allowed")
    return ('<?xml version="1.0" encoding="utf-8"?>'
            '<s:Envelope xmlns:s="%s" s:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
            '<s:Body><u:%s xmlns:u="%s">%s</u:%s></s:Body></s:Envelope>'
            % (SOAP_NS, action, spec[0], spec[2], action)).encode("utf-8")


def response_field(data, action, name):
    root = parse_xml(data)
    body = root.find("{%s}Body" % SOAP_NS)
    if body is None or len(body) != 1 or body[0].tag != "{%s}%sResponse" % (READ_ACTIONS[action][0], action):
        raise ProbeError("invalid_soap_response")
    fields = [child for child in body[0] if child.tag.rsplit("}", 1)[-1] == name]
    if len(fields) != 1 or list(fields[0]):
        raise ProbeError("invalid_state_field")
    return (fields[0].text or "").strip()


def integer(value, maximum):
    if not value.isascii() or not value.isdecimal() or len(value) > 10:
        raise ProbeError("invalid_state_value")
    number = int(value)
    if number > maximum:
        raise ProbeError("invalid_state_value")
    return number


def probe(ip, request=http_read):
    ip = address(ip)
    deadline = time.monotonic() + 12

    def read(path, body=None, action=None):
        left = deadline - time.monotonic()
        if left <= 0:
            raise ProbeError("deadline_exceeded")
        return request(ip, path, body, action, min(3.0, left))

    model_number = verify_description(read(DESCRIPTION))
    values = {}
    for action, field in (("GetZoneInfo", "HTAudioIn"), ("GetVolume", "CurrentVolume"), ("GetMute", "CurrentMute")):
        values[action] = response_field(read(READ_ACTIONS[action][1], soap_body(action), action), action, field)
    code = integer(values["GetZoneInfo"], 0xFFFFFFFF)
    volume = integer(values["GetVolume"], 100)
    mute = integer(values["GetMute"], 1)
    return {
        "schema": 1, "ok": True, "read_only": True,
        "timestamp_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "speaker": {"model": "Sonos Beam", "description_verified": True, "model_number": model_number},
        "input_audio": {"code": code, "format": FORMATS.get(code, "unknown"), "known": code in FORMATS},
        "volume": volume, "muted": bool(mute),
        "earc_link": "not_verified", "transport_content": "not_queried",
        "earc_format_evidence": "requires_earc" if code in EARC_FORMAT_CODES else "inconclusive",
        "queries": ["device_description", "GetZoneInfo", "GetVolume", "GetMute"],
        "format_reference": "https://github.com/SoCo/SoCo/blob/master/soco/core.py",
        "earc_format_reference": "https://support.sonos.com/en-us/article/supported-home-theater-audio-formats",
    }


def persist(result):
    OUTPUT.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=OUTPUT.parent,
                                         prefix=".sonos-status-", suffix=".tmp", delete=False) as file:
            temporary = Path(file.name)
            json.dump(result, file, ensure_ascii=False, indent=2)
            file.write("\n")
        os.replace(temporary, OUTPUT)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def self_test():
    description = ('<root xmlns="%s"><device><manufacturer>Sonos, Inc.</manufacturer>'
                   '<modelName>Sonos Beam</modelName><serviceList>' % DEVICE_NS)
    for service, path, _ in {item[0]: item for item in READ_ACTIONS.values()}.values():
        description += '<service><serviceType>%s</serviceType><controlURL>%s</controlURL></service>' % (service, path)
    description = (description + '</serviceList></device></root>').encode()
    calls = []
    fields = {"GetZoneInfo": ("HTAudioIn", "33554434"), "GetVolume": ("CurrentVolume", "24"),
              "GetMute": ("CurrentMute", "0")}

    def fake(ip, path, body=None, action=None, timeout=0):
        calls.append(action or "device_description")
        if body is None:
            return description
        assert body == soap_body(action) and path == READ_ACTIONS[action][1] and 0 < timeout <= 3
        key, value = fields[action]
        return ('<s:Envelope xmlns:s="%s"><s:Body><u:%sResponse xmlns:u="%s">'
                '<%s>%s</%s></u:%sResponse></s:Body></s:Envelope>'
                % (SOAP_NS, action, READ_ACTIONS[action][0], key, value, key, action)).encode()

    result = probe("10.0.0.51", fake)
    assert calls == ["device_description", "GetZoneInfo", "GetVolume", "GetMute"]
    assert result["input_audio"] == {"code": 33554434, "format": "PCM 2.0", "known": True}
    assert result["volume"] == 24 and result["muted"] is False and result["earc_link"] == "not_verified"
    assert result["earc_format_evidence"] == "inconclusive" and result["speaker"]["model_number"] is None
    assert "10.0.0.51" not in json.dumps(result) and "RINCON" not in json.dumps(result)
    assert verify_description(description.replace(b"<serviceList>", b"<modelNumber>S31</modelNumber><serviceList>")) == "S31"
    assert EARC_FORMAT_CODES <= FORMATS.keys()
    for code, evidence in ((63, "requires_earc"), (84934658, "requires_earc"),
                           (59, "inconclusive"), (33554454, "inconclusive"), (123456, "inconclusive")):
        fields["GetZoneInfo"] = ("HTAudioIn", str(code))
        observed = probe("10.0.0.51", fake)
        assert observed["earc_format_evidence"] == evidence and observed["earc_link"] == "not_verified"
    fields["GetZoneInfo"] = ("HTAudioIn", "123456")
    assert probe("10.0.0.51", fake)["input_audio"] == {"code": 123456, "format": "unknown", "known": False}
    rejected = 0
    for operation in (lambda: address("localhost"), lambda: address("10.0.0.1/24"), lambda: address("127.0.0.1"),
                      lambda: address("224.0.0.1"), lambda: address("::1"), lambda: soap_body("SetMute"),
                      lambda: verify_description(description.replace(b"Sonos Beam", b"Other Speaker")),
                      lambda: verify_description(description.replace(b"/DeviceProperties/Control", b"http://elsewhere/")),
                      lambda: parse_xml(b'<!DOCTYPE x><x/>'), lambda: integer("101", 100),
                      lambda: integer("-1", 100), lambda: integer("2", 1)):
        try:
            operation()
        except ProbeError:
            rejected += 1
    assert rejected == 12
    # Exercise the actual HTTP wrapper without sockets. The real connection
    # class intentionally has no context-manager API; always close in finally.
    original = http.client.HTTPConnection
    connections = []

    class FakeConnection:
        status = 200

        def __init__(self, host, port, timeout):
            assert host == "10.0.0.51" and port == 1400 and timeout == 3.0
            self.closed = False
            self.requests = []
            connections.append(self)

        def request(self, method, path, body=None, headers=None):
            self.requests.append((method, path, body, headers))

        def getresponse(self):
            return self

        def read(self, maximum):
            assert maximum == MAX_BODY + 1 and self.status == 200
            return description

        def close(self):
            self.closed = True

    try:
        http.client.HTTPConnection = FakeConnection
        assert http_read("10.0.0.51", DESCRIPTION) == description
        assert connections[-1].closed and connections[-1].requests[0][0] == "GET"
        http_read("10.0.0.51", READ_ACTIONS["GetMute"][1], soap_body("GetMute"), "GetMute")
        assert connections[-1].closed and connections[-1].requests[0][0] == "POST"
        assert connections[-1].requests[0][3]["SOAPAction"].endswith('#GetMute"')
        FakeConnection.status = 302
        try:
            http_read("10.0.0.51", DESCRIPTION)
            raise AssertionError("redirect accepted")
        except ProbeError as error:
            assert str(error) == "redirect_rejected"
        assert len(connections) == 3 and connections[-1].closed and len(connections[-1].requests) == 1
        try:
            http_read("10.0.0.51", READ_ACTIONS["GetMute"][1], b"bad body", "GetMute")
            raise AssertionError("unapproved body accepted")
        except ProbeError as error:
            assert str(error) == "request_not_allowed"
        assert len(connections) == 3
    finally:
        http.client.HTTPConnection = original
    print(json.dumps({"ok": True, "self_test": True, "network_access": False,
                      "negative_cases": rejected + 2, "http_wrapper_cases": 4}))


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise ProbeError("invalid_arguments")


def main():
    try:
        parser = Parser(description=__doc__)
        parser.add_argument("speaker", nargs="?", help="one explicitly supplied local speaker IPv4 (no scanning)")
        parser.add_argument("--self-test", action="store_true", help="offline parser and read-only policy checks")
        args = parser.parse_args()
        if args.self_test:
            if args.speaker is not None:
                raise ProbeError("invalid_arguments")
            self_test()
            return 0
        if args.speaker is None:
            raise ProbeError("explicit_speaker_required")
        result = probe(args.speaker)
    except ProbeError as error:
        result = {"schema": 1, "ok": False, "read_only": True,
                  "timestamp_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"), "error": str(error)}
    except (OSError, http.client.HTTPException, ValueError):
        # Never echo HTTP response bodies, destination addresses or exception text.
        result = {"schema": 1, "ok": False, "read_only": True,
                  "timestamp_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"), "error": "request_failed"}
    try:
        persist(result)
    except OSError:
        print(json.dumps({"ok": False, "error": "persist_failed", "read_only": True}))
        return 1
    print(json.dumps(result, ensure_ascii=False))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
