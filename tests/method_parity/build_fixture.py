"""Build the local SDK protocol fixture with the dependencies fetched by CMake."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import os
import subprocess

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cache", type=Path)
    parser.add_argument("build", type=Path)
    parser.add_argument("--wasm", action="store_true")
    parser.add_argument("--registration-libs", type=Path,
                        help="MinGW CMake _deps directory, for the TCP registration fixture")
    args = parser.parse_args()
    sdk = Path(__file__).resolve().parents[2]
    output = args.build.resolve()
    output.mkdir(parents=True, exist_ok=True)
    includes = [sdk]
    for name, fingerprint, relative in (
        ("aether-miscpp", "ee21", "src"), ("aether-objects", "30ce", "src"),
        ("aether-tele", "c00a", "src"), ("ae-numeric", "8a5f", ""),
        ("etl", "f551", "include"), ("stdexec", "d945", "include"),
        ("gcem", "6e67", "include"), ("libsodium", "3132", "src/libsodium/include"),
    ):
        includes.append(args.cache.resolve() / name / fingerprint / relative)

    compiler = "em++.bat" if args.wasm and os.name == "nt" else (
        "em++" if args.wasm else "g++")
    options = ["-std=c++20", "-O0", "-ffunction-sections", "-fdata-sections",
               "-DAE_TELE_ENABLED=0", "-DUTM_ID=0", "-DSODIUM_STATIC"]
    for include in includes:
        options.extend(["-I", str(include)])
    sources = [
        sdk / "tests/method_parity/smoke.cpp",
        sdk / "tests/method_parity/disabled_telemetry.cpp",
        *sorted((sdk / "aether/api_protocol/details").glob("*.cpp")),
        sdk / "aether/work_cloud_api/client_api/client_api_safe.cpp",
        sdk / "aether/work_cloud_api/client_api/client_api_unsafe.cpp",
        sdk / "aether/work_cloud_api/work_server_api/login_api.cpp",
        sdk / "aether/work_cloud_api/work_server_api/authorized_api.cpp",
        *sorted((sdk / "aether/registration/api").glob("*.cpp")),
    ]
    link = []
    destination = output / ("aether-method-parity-smoke.exe" if os.name == "nt"
                            else "aether-method-parity-smoke")
    if args.wasm:
        sources.extend(sdk / "aether/transport/websocket" / source for source in
                       ("websocket.cpp", "browser_websocket_backend.cpp"))
        sources.append(sdk / "aether/types/address.cpp")
        link.extend(["-lwebsocket.js", "-sASYNCIFY", "-sEXIT_RUNTIME=1",
                     "--shell-file", str(sdk / "tests/method_parity/shell.html")])
        destination = output / "aether-method-parity-smoke.html"
    else:
        link.append("-Wl,--gc-sections")
        if os.name == "nt":
            options.extend(["-DNOMINMAX", "-DWIN32_LEAN_AND_MEAN", "-Wa,-mbig-obj"])

    if args.registration_libs:
        if args.wasm or os.name != "nt":
            parser.error("registration fixture requires native Windows")
        sources[0] = sdk / "tests/registration_parity/local.cpp"
        sources.extend([
            sdk / "aether/registration/registration_crypto_provider.cpp",
            sdk / "aether/registration/proof_of_work.cpp",
            *sorted((sdk / "aether/crypto").glob("*.cpp")),
            *sorted((sdk / "aether/crypto/sodium").glob("*.cpp")),
        ])
        link.extend([
            str(args.registration_libs.resolve() / "libsodium-build/libsodium.a"),
            str(args.registration_libs.resolve() / "libbcrypt-build/libbcrypt.a"),
            "-lws2_32",
        ])
        destination = output / "aether-registration-local.exe"

    def compile_source(source):
        obj = output / f"{source.stem}.o"
        source_options = []
        if source.name == "proof_of_work.cpp":
            source_options = ["-I", str(args.cache.resolve() / "libbcrypt" / "ab13")]
        subprocess.run([compiler, *options, *source_options, "-c", str(source), "-o", str(obj)],
                       check=True)
        return str(obj)

    with ThreadPoolExecutor(max_workers=6) as pool:
        objects = list(pool.map(compile_source, sources))
    subprocess.run([compiler, *objects, *link, "-o", str(destination)], check=True)
    print(destination)


if __name__ == "__main__":
    main()
