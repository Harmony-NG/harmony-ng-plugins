# Steam Machine (Wake-on-LAN + SSH) — Harmony-NG 0.1.1

A local native Harmony-NG power-only device: Ethernet Wake-on-LAN wakes SteamOS;
a dedicated SSH key requests suspend. No HA, MQTT, HTTP daemon, or extra
SteamOS service beyond OpenSSH sshd. The archive contains a standalone
Dropbear client; it does not replace the Hub's SSH server or firmware.

## Compatibility / inspection

* Harmony-NG core inspected at 846a7b2255e3b27b1a7fba191eb614692219fe2e,
  VERSION 4.1.0: docs/PLUGINS.md, docs/API.md, plugin manager and IPC;
  build/build_minimal_dropbear.sh (the Hub's existing Dropbear is compiled
  server + keygen + scp, without dbclient).
* Official plugins inspected at 8b54e16297a575ea9d3ea359c8067c84a572dabc:
  template, WOL plugin, common/wol.h, common/plugin.h.
* Target: v4-time64 (MIPS32 big endian, o32, uClibc-ng time64), minimum
  Harmony-NG 4.1.0. Use only the compatible platform. No hardware contacted by the build environment.
* Dropbear 2026.94, exact original tarball checksum pinned by official core,
  client-only subset with Ed25519 host/user keys and Curve25519 key exchange.
  No password client, proxy commands, TCP forwarding or SSH config file.
  No host-key bypass used; the plugin invokes the client with strict checking
  and batch mode. Host verification uses the configured public key.

## Install and configure

First verify that the generic Harmony-NG WOL device wakes SteamOS from
suspend (already confirmed by the user) and that a dedicated passwordless
suspend rule works. Keep the old device until the new one is tested.

1. **On Steam Machine**, enable SSH if not already running:

   ```sh
   sudo systemctl enable --now sshd
   ip -4 -br addr show enp5s0
   awk '{print $2}' /etc/ssh/ssh_host_ed25519_key.pub
   ```

   Record the LAN IPv4 and the full 68-character Ed25519 public host key
   (second field only). Obtain this directly on the Steam Machine, not via
   an unauthenticated network scan. Reserve the IP and the Hub's wired IP.

   Use the following sudo rule in the root-owned
   file /etc/sudoers.d/zz-harmony-suspend, mode 0440, placed after the wheel
   rule. If setting up elsewhere, use sudo visudo -f to edit and
   sudo visudo -c to check the full configuration.

   ```text
   deck ALL=(root) NOPASSWD: /usr/bin/systemctl suspend
   ```

   Test using sudo -k then sudo -n /usr/bin/systemctl suspend, and wake with
   WOL. Do not grant passwordless sudo generally. The rule authorizes only
   that command with the exact suspend argument.

2. **On Harmony-NG**, check v4-time64 / 4.1.0 or newer, make a backup, then
   Settings → Plugins → Install another way → Upload an archive. Select the
   plugin tar.gz, not the source ZIP. Community development package;
   the Hub runs plugins as root.

3. **On the Hub over SSH**, generate a dedicated client key (never reuse
   your Mac-to-Hub key). The existing Hub dropbearkey is sufficient.
   These commands do not overwrite a pre-existing key:

   ```sh
   D=/data/harmony/plugin-data/steam-machine
   umask 077
   mkdir -p "$D/.ssh"
   chmod 700 "$D" "$D/.ssh"
   if [ ! -e "$D/.ssh/id_ed25519" ]; then
       /usr/sbin/dropbearkey -t ed25519 -f "$D/.ssh/id_ed25519"
   fi
   chmod 600 "$D/.ssh/id_ed25519"
   /usr/sbin/dropbearkey -y -f "$D/.ssh/id_ed25519"
   ```

   Copy only the output line beginning ssh-ed25519 (the public key).
   Never send the private key anywhere. The key survives plugin updates in
   plugin-data; deleting the plugin's state may require generating a new key.

4. **Back on Steam Machine as deck**, use the Hub's *wired* IPv4 (example below; replace with your own reserved address) and authorize only suspend.

   ```sh
   umask 077
   mkdir -p ~/.ssh
   chmod 700 ~/.ssh
   nano ~/.ssh/authorized_keys
   chmod 600 ~/.ssh/authorized_keys
   ```

   Append this one line, replacing the example IP with your Hub IP and the placeholder with the full public
   line from step 3, including its ssh-ed25519 prefix:

   ```text
   restrict,from="192.0.2.124",command="/usr/bin/sudo -n /usr/bin/systemctl suspend" PASTE_HUB_PUBLIC_KEY_HERE
   ```

   Keep other existing authorized_keys lines. This key cannot open an
   interactive shell, forward ports, or run arbitrary commands. The source
   restriction requires the Hub to connect from its reserved wired IP.
   If you change that IP later, update the restriction deliberately.
   Keep SSH accessible only on your trusted LAN; no port forward.

5. **Device Studio → Add Device → Steam Machine** (community plugin).
   Enter the device fields:

   | Field | Example |
   |---|---|
   | Wired Ethernet MAC | 02:11:22:33:44:55 (example only) |
   | Broadcast | 192.0.2.255 (example /24 only) |
   | IPv4 address | Actual Steam Machine IP from step 1 |
   | SSH port | 22 |
   | Username | deck |
   | SSH Ed25519 host public key | Base64 string from step 1 (no key type or comment) |

   No password or private key is entered in the web interface. The host
   key pin is written atomically to plugin data only if missing, changed or unsafe;
   it is not collected or accepted automatically from the network.

6. Test **PowerOff** while SteamOS is awake (should suspend), then **PowerOn**
   from standby. Repeat after a longer suspend. Check the plugin log with
   `cat /tmp/plugins/steam-machine.log` on the Hub if a command fails.
   A suspend that actually occurs may interrupt SSH before the exit status
   arrives; the plugin logs the result as uncertain rather than retrying.
   Do not blindly repeat a suspend if the machine is asleep.

7. Set the device power behavior to distinct PowerOn and PowerOff. Use the
   activity's normal **sent** completion policy; WOL has no acknowledgement.
   Test from Harmony remote, then replace the generic WOL device in your
   activities. The plugin has no button/navigation controls or verified
   power-state telemetry. Avoid assigning a toggle command or issuing both
   old and new power commands.

To roll back: remove the Steam Machine plugin device from activities and delete
it, then uninstall/disable the plugin. Remove just its authorized_keys line
on SteamOS, and remove the dedicated private key only if you no longer need it.
Keep any existing SSH keys and sudo rules required for other uses.

## Operation and limitations

* Magic packet: 6 bytes FF then MAC repeated 16 times, broadcast UDP port 9,
  3 sends with 20 ms gaps, equivalent to official WOL plugin. No power-state
  reply or retry loop. Ethernet adapter must support and enable magic wake.
* SSH fixed argv: dbclient -T -o BatchMode=yes -o StrictHostKeyChecking=yes
  -i [dedicated key] -p [configured port] -M 4 [username@IPv4]
  "/usr/bin/sudo -n /usr/bin/systemctl suspend".
  The client loads only the dedicated identity; default identity path is
  intentionally unused. It uses HOME=plugin data, .ssh/known_hosts generated
  from the configured pinned Ed25519 public host key. It refuses a missing
  or mismatched host key. Password and interactive prompts are disabled.
* On-demand lifecycle; no idle resident process on compatible Hub.
  Child process is asynchronously polled with a 4.5 s hard deadline;
  cancellation on supervisor stop, no blind retry. A busy instance refuses
  a concurrent command. Official on-demand queue also serializes instances.
  The fixed-argument subprocess is not a shell, no arbitrary command field.
  SSH successful exit confirms the remote command completed, not physical
  standby; SSH disconnect/timeouts do not prove failure or success.
* One global dedicated key (one Steam Machine recommended); the one pinned
  host file is checked against the selected device's config per suspend,
  and is only rewritten when needed. Existing correctly permissioned directories
  are not chmod'ed on every suspend.
  Host key rotation requires updating config with the new key obtained
  directly from the device. The private key is not included in the archive.
* Only trigger power for your own SteamOS machine. Plugin and bundled client
  run locally under Harmony-NG's existing root plugin supervision; no
  modification of core, system-wide SSH settings or SSH server binary.
* The user confirmed integrated wake and suspend on their Hub and Steam Machine. The build environment did not independently run MIPS or full IPC tests; see TEST-RESULTS.md.

## Rebuild

The repository includes the pinned upstream Dropbear source tarball and
client-only localoptions. The MIPS cross compiler is not redistributed.
Use the same official Bootlin release as Harmony-NG:

```sh
curl -fL -o toolchain.tar.xz https://toolchains.bootlin.com/downloads/releases/toolchains/mips32/tarballs/mips32--uclibc--stable-2026.08-1.tar.xz
echo 'bc4529aec62251d2dc59215944354b571dd8a66c4cfb17a552663f50a6d9e290  toolchain.tar.xz' | sha256sum -c -
tar -xJf toolchain.tar.xz
export TC_PREFIX="$PWD/mips32--uclibc--stable-2026.08-1/bin/mips-buildroot-linux-uclibc-"
make test
make client
make package TC_PREFIX="$TC_PREFIX"
```

For the optional host SSH interoperability test, unpack original source
into host-build; copy dropbear-localoptions.h as localoptions.h in the
unpacked directory, configure with --enable-bundled-libtom --disable-zlib
--disable-lastlog --disable-utmp --disable-utmpx --disable-wtmp
--disable-wtmpx --disable-loginfunc and make PROGRAMS="dbclient dropbearkey"
MULTI=0. Then run python3 tests/test_ssh.py on a Linux host with OpenSSH sshd
and a permitted loopback listener. The test starts a temporary loopback SSH
server with a harmless forced echo command; it never suspends the host.

## Marketplace and support

This is an independent community plugin, not an official Harmony-NG release.
For manual installation use the release archive, not GitHub’s automatically generated source ZIP.
To add the independent catalog, use Settings → Plugins → Repositories and enter:

`https://raw.githubusercontent.com/ChronosWing/harmony-ng-steam-machine/main/repository.json`

Open an issue in this repository with your Harmony-NG version, platform and redacted logs.
Do not post private keys, your real device MAC addresses or local network details.
