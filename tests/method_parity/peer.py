"""Serve the static Wasm probe and an independent synthetic WebSocket peer."""
import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import struct
from threading import Thread
from websockets.sync.server import serve

TARGET = bytes.fromhex("12345678123456789abc0123456789ab")
BENEFICIARY = bytes.fromhex("12345678123456789abc0123456789ac")
CREDITS = 0x0000000201020304


def frame(data):
    assert len(data) < 250
    return bytes([len(data)]) + data


def peer(connection):
    expected = frame(bytes([5]) + TARGET + frame(bytes([3, 8])))
    received = connection.recv(timeout=5)
    if received != expected:
        raise ValueError(f"unexpected request: {received!r}")
    responses = struct.pack("<BqB", 48, CREDITS, 53) + BENEFICIARY
    packet = frame(bytes([22]) + TARGET + frame(responses))
    connection.send(packet[:8])
    connection.send(packet[8:])
    print("PASS WebSocket peer validated the request and sent two synthetic replies",
          flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    http = ThreadingHTTPServer(("127.0.0.1", 18765),
                              partial(SimpleHTTPRequestHandler, directory=args.root))
    with http, serve(peer, "127.0.0.1", 18764) as websocket:
        Thread(target=http.serve_forever, daemon=True).start()
        print("Ready on 127.0.0.1 ports 18764 and 18765", flush=True)
        websocket.serve_forever()


if __name__ == "__main__":
    main()
