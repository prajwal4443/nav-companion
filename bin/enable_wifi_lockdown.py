"""Turn on com.apple.mobile.wireless_lockdown/EnableWifiConnections over USB using the existing pairing record."""
import os
import ssl
import sys
import socket
import struct
import plistlib
import tempfile

UDID = sys.argv[1]
PAIR_RECORD_PATH = f"/var/lib/lockdown/{UDID}.plist"
LOCKDOWN_PORT = 62078


def send_usbmux_message(mux_socket, message, tag):
    payload = plistlib.dumps(message)
    mux_socket.sendall(struct.pack("<IIII", 16 + len(payload), 1, 8, tag) + payload)
    header = recv_exact(mux_socket, 16)
    length = struct.unpack("<IIII", header)[0]
    return plistlib.loads(recv_exact(mux_socket, length - 16))


def recv_exact(stream, count):
    chunks = b""
    while len(chunks) < count:
        chunk = stream.recv(count - len(chunks))
        if not chunk:
            raise ConnectionError("connection closed")
        chunks += chunk
    return chunks


def send_lockdown_request(stream, request):
    payload = plistlib.dumps(request)
    stream.sendall(struct.pack(">I", len(payload)) + payload)
    length = struct.unpack(">I", recv_exact(stream, 4))[0]
    return plistlib.loads(recv_exact(stream, length))


def find_usb_device_id(udid):
    mux_socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    mux_socket.connect("/var/run/usbmuxd")
    device_list = send_usbmux_message(mux_socket, {"MessageType": "ListDevices", "ProgName": "wifi-enable"}, 1)
    mux_socket.close()
    for device in device_list["DeviceList"]:
        properties = device["Properties"]
        if properties.get("SerialNumber") == udid and properties.get("ConnectionType") == "USB":
            return device["DeviceID"]
    raise SystemExit(f"{udid} not found on USB")


def connect_lockdown(device_id):
    mux_socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    mux_socket.connect("/var/run/usbmuxd")
    port_big_endian = struct.unpack("<H", struct.pack(">H", LOCKDOWN_PORT))[0]
    reply = send_usbmux_message(mux_socket, {"MessageType": "Connect", "DeviceID": device_id,
                                             "PortNumber": port_big_endian, "ProgName": "wifi-enable"}, 2)
    if reply.get("Number") != 0:
        raise SystemExit(f"usbmuxd connect failed: {reply}")
    return mux_socket


def wrap_with_host_certificate(raw_socket, pair_record):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.set_ciphers("ALL:@SECLEVEL=0")
    with tempfile.TemporaryDirectory() as key_directory:
        certificate_path = os.path.join(key_directory, "host.pem")
        key_path = os.path.join(key_directory, "host.key")
        with open(certificate_path, "wb") as certificate_file:
            certificate_file.write(pair_record["HostCertificate"])
        with open(key_path, "wb") as key_file:
            key_file.write(pair_record["HostPrivateKey"])
        context.load_cert_chain(certificate_path, key_path)
    return context.wrap_socket(raw_socket)


def main():
    with open(PAIR_RECORD_PATH, "rb") as pair_file:
        pair_record = plistlib.load(pair_file)
    lockdown_socket = connect_lockdown(find_usb_device_id(UDID))
    session_reply = send_lockdown_request(lockdown_socket, {
        "Label": "wifi-enable", "Request": "StartSession",
        "HostID": pair_record["HostID"], "SystemBUID": pair_record["SystemBUID"]})
    if "Error" in session_reply:
        raise SystemExit(f"StartSession failed: {session_reply}")
    secure_socket = wrap_with_host_certificate(lockdown_socket, pair_record) \
        if session_reply.get("EnableSessionSSL") else lockdown_socket
    set_reply = send_lockdown_request(secure_socket, {
        "Label": "wifi-enable", "Request": "SetValue", "Domain": "com.apple.mobile.wireless_lockdown",
        "Key": "EnableWifiConnections", "Value": True})
    print("SetValue:", set_reply)
    check_reply = send_lockdown_request(secure_socket, {
        "Label": "wifi-enable", "Request": "GetValue", "Domain": "com.apple.mobile.wireless_lockdown"})
    print("Now:", check_reply.get("Value"))


main()
