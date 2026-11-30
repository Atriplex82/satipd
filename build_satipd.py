#!/usr/bin/env python3
"""Build the Linux SAT>IP converter and generate client playlists."""

import argparse
import ipaddress
import json
import os
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
HTTP_PORT = 8766
RTSP_PORT = 554
DEFAULT_CC = "arm-linux-gnueabi-gcc"

# Satellite transponders from the TV's Astra 19.2E plan. The TSL database
# stores them in 100 Hz units; convert to kHz for the SAT>IP URL (MHz/1000).
DVBS_TSL = [
    107290000, 107585000, 107730000, 107880000, 108020000, 108180000,
    108320000, 108470000, 108760000, 108910000, 109060000, 109210000,
    109355000, 109640000, 109790000, 109930000, 110080000, 110380000,
    110520000, 110670000, 110820000, 110970000, 111120000, 111265000,
    111560000, 111855000, 112290000, 112440000, 112580000, 112730000,
    112880000, 113030000, 113170000, 113470000, 113620000, 113760000,
    113910000, 114207500, 114640000, 114940000, 115232500, 115380000,
    115520000, 115820000, 116710000, 117390000, 117580000, 117780000,
    117975000, 118370000, 118560000, 118950000,
]
DVBS_KHZ = [value // 10 for value in DVBS_TSL]


def dvbt_khz(number):
    """A valid 8 MHz UHF DVB-T centre, then three VHF centres for 50-52."""
    if number <= 49:
        return 474000 + 8000 * (number - 1)
    return 177500 + 7000 * (number - 50)


def dvbc_khz(number):
    """A valid 8 MHz cable centre from 114 MHz upwards."""
    return 114000 + 8000 * (number - 1)


def read_routes(playlist):
    routes = []
    numbers = set()
    pending = None
    for line_number, line in enumerate(
        playlist.read_text(encoding="utf-8-sig").splitlines(), 1
    ):
        line = line.strip()
        if line.startswith("#EXTINF:"):
            if pending:
                raise ValueError(f"Missing stream URL for channel {pending[0]}")
            _, _, title = line.partition(",")
            entry = re.fullmatch(r"\(([0-9]+)\)\s*(.+)", title.strip())
            if not entry:
                raise ValueError(f"Expected '(number) name' on line {line_number}")
            number, name = int(entry[1]), entry[2].strip()
            if not 1 <= number <= len(DVBS_KHZ) or number in numbers:
                raise ValueError(f"Expected a unique channel number from 1 to "
                                 f"{len(DVBS_KHZ)} on line {line_number}")
            if not name or not name.isprintable():
                raise ValueError(f"Invalid channel name on line {line_number}")
            numbers.add(number)
            pending = (number, name)
            continue
        if not line or line.startswith("#"):
            continue
        endpoint = re.fullmatch(r"rtp://(?:([0-9.]+)@)?([0-9.]+):([0-9]+)", line)
        if not pending or not endpoint:
            raise ValueError(f"Expected a named RTP multicast stream on line {line_number}")
        source, group, port = endpoint.groups()
        port = int(port)
        if not ipaddress.IPv4Address(group).is_multicast or not 1 <= port <= 65535:
            raise ValueError(f"Invalid multicast endpoint on line {line_number}")
        if source:
            ip = ipaddress.IPv4Address(source)
            if ip.is_multicast or ip.is_unspecified or int(ip) == 0xffffffff:
                raise ValueError(f"Invalid multicast source on line {line_number}")
        number, name = pending
        routes.append({
            "number": number,
            "name": name,
            "group": group,
            "port": port,
            "source": source or "",
            "freq_khz": dvbt_khz(number),
            "dvbc_khz": dvbc_khz(number),
            "dvbs_khz": DVBS_KHZ[number - 1],
        })
        pending = None
    if pending or not routes:
        raise ValueError("The playlist is empty or missing its final stream URL")
    routes.sort(key=lambda item: item["number"])
    return routes


def write_header(header, routes):
    with header.open("w", encoding="utf-8") as out:
        out.write("#define CHANNEL_COUNT %d\n" % len(routes))
        out.write("static const struct channel channels[] = {\n")
        for route in routes:
            out.write('    {%s, %d, %s, %d, %s, %d, %d, %d},\n' % (
                json.dumps(route["name"], ensure_ascii=False).replace("?", r"\?"),
                route["number"],
                json.dumps(route["group"]),
                route["port"],
                json.dumps(route["source"]),
                route["freq_khz"],
                route["dvbc_khz"],
                route["dvbs_khz"],
            ))
        out.write("};\n")


SYSTEMS = {
    "dvbt": ("freq_khz", "msys=dvbt&tmode=8k&bw=8&mtype=64qam&gi=14&fec=23&specinv=0"),
    "dvbc": ("dvbc_khz", "msys=dvbc&sr=6900&mtype=256qam&specinv=0"),
    "dvbs": ("dvbs_khz", "msys=dvbs2&pol=h&sr=22000&ro=0.35"),
}


def playlist_text(routes, host, system, rtsp_port):
    key, params = SYSTEMS[system]
    lines = ["#EXTM3U"]
    for route in routes:
        lines.append("#EXTINF:0,%d. %s" % (route["number"], route["name"]))
        lines.append("#EXTVLCOPT:network-caching=1000")
        lines.append(
            "rtsp://%s:%d/?src=1&freq=%.3f&%s&pids=0"
            % (host, rtsp_port, route[key] / 1000.0, params)
        )
    return "\n".join(lines) + "\n"


def build(playlist, output, cc, host, sysroot=None, gcc_dir=None, *,
          native=False, rtsp_port=RTSP_PORT, http_port=HTTP_PORT):
    routes = read_routes(playlist)
    if output.name in {"satip.m3u", "satip-dvbt.m3u", "satip-dvbs.m3u",
                       "satip_multicast.txt"}:
        raise ValueError("Choose an executable name distinct from the generated playlists")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as directory:
        stage = Path(directory).resolve()
        write_header(stage / "satip_resources.h", routes)
        binary = stage / "satipd"
        command = [cc]
        if gcc_dir:
            command.append("-B" + gcc_dir)
        if sysroot:
            command.append("--sysroot=" + str(sysroot))
        if not native:
            command.extend(["-march=armv7-a", "-mfloat-abi=soft", "-static", "-s"])
        command.extend([
            "-std=c99", "-Os", "-Wall", "-Wextra", "-Werror",
            "-pthread",
            "-I", str(stage), str(ROOT / "satipd.c"), "-o", str(binary),
        ])
        environment = os.environ.copy()
        host_libs = Path(sysroot) / "usr/lib/x86_64-linux-gnu" if sysroot else None
        if host_libs and host_libs.is_dir():
            existing = environment.get("LD_LIBRARY_PATH")
            environment["LD_LIBRARY_PATH"] = str(host_libs) + (
                ":" + existing if existing else "")
        subprocess.run(command, check=True, env=environment)
        if not native:
            with binary.open("rb") as file:
                header = file.read(52)
            if (len(header) != 52 or header[:6] != b"\x7fELF\x01\x01"
                    or int.from_bytes(header[18:20], "little") != 40):
                raise ValueError("The build did not produce a 32-bit little-endian ARM executable")
        os.replace(binary, output)
    for system, name in (("dvbc", "satip.m3u"), ("dvbt", "satip-dvbt.m3u"),
                         ("dvbs", "satip-dvbs.m3u")):
        (output.parent / name).write_text(
            playlist_text(routes, host, system, rtsp_port), encoding="utf-8")
    (output.parent / "satip_multicast.txt").write_text(
        "#EXTM3U_DOWNLOAD\n#EXTUPDATE: On\n#EXTUSE_NIT_LCN: Off\n"
        "#EXTUSE_SDT_NAME: Off\nhttp://%s:%d/satip.m3u\n" % (host, http_port),
        encoding="utf-8")
    print(f"Built {output} with {len(routes)} channels for {host}")


def port_number(text):
    port = int(text)
    if not 1 <= port <= 65535:
        raise argparse.ArgumentTypeError("expected a port from 1 to 65535")
    return port


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native", action="store_true", help="build for the current Linux host")
    parser.add_argument("--cc", help="compiler (default: cc for native, ARM cross compiler otherwise)")
    parser.add_argument("--sysroot", type=Path)
    parser.add_argument("--gcc-dir")
    local_playlist = ROOT / "TV_list.m3u"
    default_playlist = local_playlist if local_playlist.is_file() else ROOT / "example.m3u"
    parser.add_argument("--playlist", type=Path, default=default_playlist)
    parser.add_argument("--output", type=Path, default=ROOT / "dist" / "satipd")
    parser.add_argument("--host", type=ipaddress.IPv4Address, default="127.0.0.1",
                        help="server IPv4 address used in the generated playlists")
    parser.add_argument("--rtsp-port", type=port_number, default=RTSP_PORT)
    parser.add_argument("--http-port", type=port_number, default=HTTP_PORT)
    arguments = parser.parse_args()
    compiler = arguments.cc or ("cc" if arguments.native else DEFAULT_CC)
    try:
        build(arguments.playlist, arguments.output, compiler, arguments.host,
              arguments.sysroot, arguments.gcc_dir, native=arguments.native,
              rtsp_port=arguments.rtsp_port, http_port=arguments.http_port)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
