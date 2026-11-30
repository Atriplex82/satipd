# Deployment and boot startup

Build `satipd` for the machine that runs the converter and use a playlist reachable from that machine. Deploy the executable from your build. The channel list is compiled in. Keep the generated M3U playlists or the download descriptor on the client side if it can import them. The server also publishes its current DVB-C list at `http://SERVER:8766/satip.m3u`.

## Linux host with systemd

On the target host, build with `python3 build_satipd.py --native` or copy in a build for its architecture. From the directory containing the release files, install the executable and unit.

```sh
sudo install -m 0755 dist/satipd /usr/local/bin/satipd
sudo install -m 0644 satipd.service /etc/systemd/system/satipd.service
sudo systemctl daemon-reload
sudo systemctl enable --now satipd.service
systemctl status satipd.service
journalctl -u satipd.service -b
```

The unit runs in the foreground under systemd and waits for a LAN IPv4 address. It uses RTSP port 554. To update the lineup, rebuild and install the new executable, then run `sudo systemctl restart satipd.service`. To turn off automatic startup and stop the converter, run `sudo systemctl disable --now satipd.service`.

## Panasonic TX-55EXW584

This procedure requires an administrative shell, file transfer, and a compatible BusyBox at `/usr/local/bin/busybox`. The launcher keeps the existing data path `/apps_nv/b2g/frequenz`. The startup configuration was observed on firmware 3.242.

Panasonic's public documentation does not describe an owner-accessible root shell for this model. Check the installed version under **Menu → Help → System information** and ask Panasonic whether it offers an authorized service console for that version. If you already have shell access, run `/usr/local/bin/busybox id -u` on the TV. Output `0` confirms the shell has the root privileges required for the boot changes. [Panasonic firmware documentation](https://av.jpn.support.panasonic.com/support/global/cs/tv/download/fw/eu_2017/down_eu_uk_cis_02.html) · [Panasonic TV support](https://television.panasonic.com/de-de/pages/tv-support)

If you cannot obtain an administrative shell, run the converter on a [separate Linux host](#linux-host-with-systemd) that can receive the multicast streams. Select the converter on the TV under **DVB-via-IP**.

1. On the build machine, build for ARMv7 soft-float with `python3 build_satipd.py --playlist TV_list.m3u --host TV_LAN_IP`. Replace `TV_LAN_IP` with the TV's IPv4 address.
2. Transfer `dist/satipd` and `boot_hook.sh` to the TV as `/tmp/satipd` and `/tmp/boot_hook.sh`.
3. In the TV shell, install the executable to persistent storage. The temporary filename lets you replace an existing executable while its old process is still running.

   ```sh
   /usr/local/bin/busybox sh -eu <<'SH'
   bb=/usr/local/bin/busybox
   data_dir=/apps_nv/b2g/frequenz
   "$bb" mkdir -p "$data_dir"
   "$bb" cp /tmp/satipd "$data_dir/satipd.new"
   "$bb" chmod 755 "$data_dir/satipd.new"
   "$data_dir/satipd.new" --help
   "$bb" mv -f "$data_dir/satipd.new" "$data_dir/satipd"
   SH
   ```

4. On this firmware, the root filesystem is mounted read-only at boot. Install the launcher there and back up any previous copy. The shell restores the read-only mount on exit.

   ```sh
   /usr/local/bin/busybox sh -eu <<'SH'
   bb=/usr/local/bin/busybox
   hook=/usr/local/bin/fz_boot.sh
   "$bb" sh -n /tmp/boot_hook.sh
   "$bb" mount -o remount,rw /
   trap '"$bb" mount -o remount,ro /' 0
   if [ -f "$hook" ]; then
       backup=$("$bb" mktemp "$hook.backup.XXXXXX")
       "$bb" cp -p "$hook" "$backup"
       printf 'Previous launcher saved at %s\n' "$backup"
   fi
   "$bb" cp /tmp/boot_hook.sh "$hook.new"
   "$bb" chmod 755 "$hook.new"
   "$bb" mv -f "$hook.new" "$hook"
   "$bb" sync
   SH
   ```

5. If a startup entry already invokes `/usr/local/bin/fz_boot.sh`, continue to the reboot. For a first installation on this firmware, check that `/usr/target/startrc` contains `source /usr/target/nfs_route`. If it does and `/usr/target/nfs_route` is absent, create that file with the single line `/usr/local/bin/fz_boot.sh`, using the same read-write mount procedure as step 4. If the file exists with other content, preserve the existing configuration and add the launcher call only if that configuration is intended to run it.
6. Reboot the TV. From another machine, open `http://TV_LAN_IP:8766/description.xml` and `http://TV_LAN_IP:8766/satip.m3u`. Check the launcher log in `/tmp/satipd-boot.*` and the server log in `/apps_nv/b2g/frequenz/satipd.log` if it fails to respond. The launcher returns immediately, waits up to 180 seconds for the executable to become available, then starts `satipd`, which waits for a LAN IPv4 address.

On later lineup updates, repeat the executable copy in steps 1–3 and reboot. To roll back the hook, restore the saved launcher. For a first installation, remove the startup entry you added. Apply either change using the same read-write mount procedure, then reboot.

For a manual start after steps 1–3, run `/apps_nv/b2g/frequenz/satipd --start --wait-for-network --log /apps_nv/b2g/frequenz/satipd.log` from the TV shell while the converter is stopped.
