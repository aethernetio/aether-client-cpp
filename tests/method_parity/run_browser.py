"""Run the parity test in a real headless Chrome against the loopback fixture."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from urllib.request import urlopen

from websockets.sync.client import connect


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("build", type=Path)
    cli.add_argument("--chrome", default=Path(os.environ["ProgramFiles"]) /
                     "Google/Chrome/Application/chrome.exe", type=Path)
    args = cli.parse_args()
    with tempfile.TemporaryDirectory(prefix="aether-parity-", dir=Path.cwd() / "work") as profile:
        with subprocess.Popen([sys.executable, str(Path(__file__).with_name("peer.py")),
                               str(args.build)]) as peer:
            try:
                deadline = time.monotonic() + 20
                url = "http://127.0.0.1:18765/aether-method-parity-smoke.html"
                while True:
                    try:
                        with urlopen(url, timeout=1):
                            break
                    except OSError:
                        if peer.poll() is not None or time.monotonic() >= deadline:
                            raise
                        time.sleep(0.1)
                with subprocess.Popen([str(args.chrome), "--headless", "--no-first-run",
                                       "--disable-background-networking",
                                       "--remote-debugging-port=18766",
                                       f"--user-data-dir={profile}", url],
                                      stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL) as browser:
                    try:
                        run_browser(deadline)
                    finally:
                        browser.terminate()
            finally:
                peer.terminate()


def run_browser(deadline):
    while time.monotonic() < deadline:
        try:
            with urlopen("http://127.0.0.1:18766/json/list", timeout=1) as response:
                tabs = json.load(response)
            target = next(tab for tab in tabs if "aether-method-parity-smoke" in tab["url"])
            break
        except (OSError, StopIteration):
            time.sleep(0.1)
    else:
        raise RuntimeError("Chrome did not expose the fixture page")
    with connect(target["webSocketDebuggerUrl"]) as debugger:
        while time.monotonic() < deadline:
            debugger.send(json.dumps({
                "id": 1, "method": "Runtime.evaluate",
                "params": {"expression": "document.querySelector('#result')?.textContent",
                           "returnByValue": True},
            }))
            result = json.loads(debugger.recv(timeout=2))
            value = result.get("result", {}).get("result", {}).get("value", "")
            if value.startswith(("PASS ", "FAIL ")):
                print(f"Chrome: {value}")
                if value.startswith("FAIL "):
                    raise RuntimeError(value)
                return
            time.sleep(0.1)
    raise RuntimeError("No result from the Wasm fixture")


if __name__ == "__main__":
    main()
