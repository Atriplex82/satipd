# IPTV to SAT>IP converter

`satipd` runs on Linux and exposes IPv4 RTP/MPEG-TS multicast streams as SAT>IP channels. It maps each channel to synthetic DVB-C, DVB-T and DVB-S/S2 tuning frequencies and forwards RTP/RTCP over unicast UDP or interleaved RTSP/TCP. The host needs network access to the multicast streams. Created by AI

## Build and run

You need Python 3 and a C compiler with Linux headers and POSIX threads. Copy `example.m3u` to `TV_list.m3u` and replace its placeholder URLs with your streams. Use a unique channel number from 1 to 52, written as `(number) Channel name` after the comma on each `#EXTINF` line. The input URL can be `rtp://GROUP:PORT` or `rtp://SOURCE@GROUP:PORT` for source-specific multicast. The lineup is compiled in, so rebuild after editing it.

```sh
python3 build_satipd.py --native
./dist/satipd --rtsp-port 8554
```

In another terminal, open `http://127.0.0.1:8766/satip.m3u` to get the DVB-C playlist with the running server's port. For clients on another device, use the converter host's LAN address. The daemon advertises the first active non-loopback IPv4 address it finds. Pass `--ip` to select the advertised address on a host with multiple interfaces. The RTSP and HTTP listeners bind to all IPv4 interfaces.

The default RTSP port is 554. Use it when your client expects the standard SAT>IP port. Binding it may require the host to grant the service permission to use a privileged port. Use `satipd --help` for the HTTP port, logging, background operation and SSDP options.

## Build for ARMv7

With an `arm-linux-gnueabi-gcc` toolchain installed, omit `--native` to build a static ARMv7 soft-float executable. Copy the executable to a compatible Linux host where you can run commands.

```sh
python3 build_satipd.py --playlist TV_list.m3u --host 192.0.2.20
```

Replace `192.0.2.20` with the converter host's LAN IPv4 address. Use `--cc`, `--sysroot` and `--gcc-dir` to select a custom cross-toolchain.

See [deployment and boot startup](DEPLOYMENT.md) for the systemd service, the Panasonic startup launcher, and the files to copy to each target.

## Connect a client

- `http://SERVER:8766/description.xml` serves the SAT>IP device description.
- `http://SERVER:8766/satip.m3u` serves the current DVB-C playlist.
- With SSDP enabled, the server appears as **IPTV SAT>IP Converter** on the LAN.
- The build writes DVB-C, DVB-T and DVB-S2 playlists alongside the executable, plus a `satip_multicast.txt` download descriptor. Set the build's `--host`, `--rtsp-port` and `--http-port` to match the server if you distribute these files to clients. Use `--output` to select a different output location.

On Panasonic TVs, use the **DVB-via-IP** signal source to discover the server. On the TX-55EXW584, discovery and scan requests were observed, but successful channel storage has yet to be verified.
