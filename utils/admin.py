"""
RETCON administration utility — crns edition.

Speaks LXMF over the crns C++ reticulum stack via its python binding
(libcrns.so). The crns host owns the mesh interfaces declared in
~/.reticulum/config (same rnsd config format python rns uses); this console
is the application layer on top: an lxmf.delivery destination that receives
operator commands and replies.

meant to be run from main as a subprocess, not imported:
    python utils/admin.py <admin_name>

Requires: the crns python package on PYTHONPATH (vendored to
./python_packages/crns by install_retcon_locally.sh) and CRNS_LIBRARY
pointing at libcrns.so.
"""
import os
import sys
import asyncio
import time
import threading
import json
import subprocess
import msgpack

# where the crns python package + libcrns.so were vendored by the installer.
# Paths must be set up before `from crns import ...` below.
UTILS_DIR = os.path.dirname(os.path.realpath(__file__))
REPO_ROOT = os.path.dirname(UTILS_DIR)
CRNS_LIB_DIR = os.path.join(REPO_ROOT, "crns_lib")
sys.path.insert(0, os.path.join(REPO_ROOT, "python_packages"))

if CRNS_LIB_DIR not in os.environ.get("CRNS_LIBRARY", ""):
    libs = sorted(os.listdir(CRNS_LIB_DIR)) if os.path.isdir(CRNS_LIB_DIR) else []
    if libs:
        os.environ["CRNS_LIBRARY"] = os.path.join(CRNS_LIB_DIR, libs[0])

from crns import (
    Reticulum,
    AnnounceHandler,
    Identity,
    Destination,
    STAMP_STATE_NONE,
    STAMP_STATE_MINTING,
    STAMP_STATE_INSTALLED,
    STAMP_STATE_FAILED,
)

from rns_config_gen import get_recton_config

# LXMF announce app_data peer_data shape (LXMRouter.get_announce_app_data):
#   1.3.2: [display_name, ceil(stamp_cost) or None, [SF_COMPRESSION], stamp_cost]
#          -- the 4th element is the raw (un-quantized) stamp cost, a
#          transitional mechanism LXMF 1.3.2 appends for the 1.6.2 stamp era;
#          older clients read only [0..2], so the shape stays back-compatible.
#   stamp_cost is None for a delivery destination (it is the propagation
#   cost a PN announces, not ours), which also matches what lxmf 1.3.2
#   itself would pack for this destination.
SF_COMPRESSION = 0x00


def pack_display_name_app_data(display_name: str) -> bytes:
    """Pack the LXMF peer_data announce app_data so python clients see our
    display name in announces (what meshchat/nomadnet parse). Byte-exact
    with LXMF 1.3.2's LXMRouter.get_announce_app_data for a delivery
    destination: display_name rides as utf-8 BYTES (the reference
    .encode()s before packing), and the trailing raw stamp_cost is None."""
    return msgpack.packb(
        [display_name.encode("utf-8"), None, [SF_COMPRESSION], None],
        use_bin_type=True,
    )


class RetconAdmin:
    """ The actual admin functionality (config + OS level)"""

    def __init__(self, name):
        self.config = get_recton_config(None) # always the active profile
        self.name = name

    # write the config to the active profile
    def write_config(self):
        profile_path = os.path.join(REPO_ROOT, "retcon_profiles", "active")
        with open(profile_path, 'wb') as fout:
            self.config.write(fout)

    def reboot(self):
        # trigger the shutdown
        subprocess.Popen(f"sleep 3; sudo reboot",shell=True)

    def toggle_ssh(self):
        status = self.ssh_enabled

        # toggle it off or on
        if status:
            subprocess.Popen(f"sudo systemctl stop ssh", shell=True)
        else:
            subprocess.Popen(f"sudo systemctl start ssh", shell=True)

    def set_time(self, epoch):
        p = subprocess.Popen(f"sudo date -s '@{epoch}'", shell=True, stdout=subprocess.PIPE)
        out, err = p.communicate()
        return out

    def reset_reticulum_config(self):
        subprocess.Popen(f"cd ~/.reticulum && rm -rf `ls ~/.reticulum | grep -v interfaces`", shell=True)

    @property
    def ssh_enabled(self):
         p = subprocess.Popen("sudo systemctl status ssh", shell=True, stdout=subprocess.PIPE)
         out, err = p.communicate()
         return b"active (running)" in out

    @property
    def profile_name(self):
        return self.config['retcon'].get("name", "no name")

    @property
    def announce_every(self):
        return float(self.config['retcon'].get("announce_every", 10*60)) #announce every 10 mins

    @property
    def admins(self):
        return self.config['retcon'].get("admins","").split(",")

    @property
    def client_iface(self):
        return self.config['retcon']["wifi"].get("client_iface", None)

    @property
    def password(self):
        """A Passowrd to authenticate a user as an admin over an admin interface like LXMF or html"""
        return self.config['retcon'].get("password", None)

    @property
    def client_ap_psk(self):
        return self.config["retcon"]['wifi'].get('client_ap_psk',"")

    @client_ap_psk.setter
    def client_ap_psk(self, psk):
        self.config["retcon"]['wifi']['client_ap_psk'] = psk
        self.config["retcon"]['client_info_changed'] = True
        self.write_config()

    @property
    def client_ap_ssid(self):
        return self.config["retcon"]['wifi'].get('client_ap_prefix',"")

    @client_ap_ssid.setter
    def client_ap_ssid(self, ssid):
        self.config["retcon"]['wifi']['client_ap_prefix'] = ssid
        self.config["retcon"]['client_info_changed'] = True
        self.write_config()

    @property
    def client_info_changed(self):
        """
        Flag that indicates the client config has been changed by a user.
        Useful to know if we need to show Wizards or tips during setup
        """
        self.config["retcon"].get('client_info_changed', False)

    @property
    def is_transport(self):
        return self.config['retcon'].get("mode", "ui") == "transport"

    @property
    def config_str(self):
        with open(os.devnull, "wb") as sink:
            self.config.write(sink)
        # configobj writes to a file object; render through a temp file to
        # keep this free of third-party stream wrappers
        import io
        buf = io.BytesIO()
        self.config.write(buf)
        return buf.getvalue().decode()

    @config_str.setter
    def config_str(self, value:str):
        import io
        new_config = None
        buf = io.BytesIO(value.encode())
        # lazy import keeps ConfigObj usage identical to the python-rns era
        from configobj import ConfigObj
        new_config = ConfigObj(buf, interpolation=False)
        self.config = new_config
        self.write_config()

    def is_admin(self, user_id, password):
        return user_id in self.admins or (self.password is not None and password == self.password)

    @property
    def connected_ap(self):
        """ What AP are we connected to? (best-effort via nmcli)"""
        try:
            out = subprocess.run(
                ["nmcli", "-t", "-f", "NAME,DEVICE,STATE", "con", "show", "--active"],
                capture_output=True, text=True, timeout=5
            ).stdout
            for line in out.splitlines():
                parts = line.split(":")
                if len(parts) >= 3 and "wlan" in parts[1]:
                    return parts[0]
            return None
        except Exception:
            return None


class LXMFAdminConsole:
    """
    The RETCON admin console over LXMF, backed by crns.

    Owns the crns Reticulum host (the loop thread lives in libcrns_host).
    Registers the lxmf.delivery destination, announces with the node's
    display name, receives admin commands, and replies opportunistically.
    """

    def __init__(self, admin: RetconAdmin):
        self.admin = admin
        self._response_queue = []
        self._announced_peers = {}
        self._identity_path = os.path.expanduser("~/retcon/storage/identity")
        self._stamp_path = os.path.expanduser("~/retcon/storage/destination_stamp")
        # Human-readable stamp status for the `status` command; kept current
        # by the provisioning paths below.
        self._stamp_status = "provisioning…"

        os.makedirs(os.path.dirname(self._identity_path), exist_ok=True)

        # Bring the crns host up on the standard config dir. This parses the
        # same ~/.reticulum/config python rns used, and owns the interfaces.
        self.r = Reticulum("~/.reticulum")
        self.dest = self.r.register_destination(
            "lxmf.delivery", identity_file=self._identity_path
        )
        self.r.set_inbound_handler(self.on_lxmf_recv, destination=self.dest)
        self.r.register_announce_handler(self)
        # the loop thread must be running before any traffic flows
        self.r.start()
        # §164: restore or mint the destination stamp — mint-once-per-identity.
        # Restore is instant; a first-boot mint runs in the background with
        # progress on the console so it never looks like a hang.
        self._provision_stamp()

    # -- §164: destination-stamp provisioning -----------------------------

    def _provision_stamp(self):
        """Mint once, restore forever (crns ABI 2.6.0 persistence seam).

        A destination stamp is a static proof-of-work artifact: no expiry,
        no rotation, valid forever for this destination hash. So on boot we
        either restore the persisted artifact (verified inside the library
        against the destination's public material — a file that outlived an
        identity change is rejected and we fall back to minting), or we let
        the boot mint run and persist the result for every later boot.
        """
        if os.path.exists(self._stamp_path):
            try:
                with open(self._stamp_path, "r", encoding="utf-8") as fin:
                    rec = json.load(fin)
                stamp = bytes.fromhex(rec["stamp"])
                value_fp = int(rec["value_fp"])
                if bytes.fromhex(rec["dest"]) != self.dest.hash:
                    raise ValueError("file is for a different destination (identity changed?)")
                self.r.install_destination_stamp(self.dest, stamp, value_fp)
                self._stamp_status = (
                    f"stamp: installed (restored from storage; "
                    f"minted {rec.get('minted_at', 'unknown date')})"
                )
                print(f"[retcon] destination stamp restored from {self._stamp_path} —", flush=True)
                print("[retcon] announces carry the stamp ext immediately, no mint needed.", flush=True)
                return
            except Exception as e:
                print(f"[retcon] persisted stamp unusable ({e}); falling back to minting.", flush=True)

        # No artifact: the boot mint is armed by [stamps] stamp_destinations
        # and already running on the host loop. Tell the operator what is
        # happening — a first boot spends real seconds here and must not
        # look like a hang — then persist the result once it lands.
        print("[retcon] " + "-" * 68, flush=True)
        print("[retcon]  FIRST BOOT for this identity: minting the destination", flush=True)
        print("[retcon]  stamp — a one-time proof-of-work (the [stamps]", flush=True)
        print("[retcon]  destination_value cost, 25.0 bits by default). Expect", flush=True)
        print("[retcon]  roughly 1–3 minutes on this hardware.", flush=True)
        print("[retcon]  The console is already UP: LXMF commands work now.", flush=True)
        print("[retcon]  Only this node's announces stay invisible to enforcing", flush=True)
        print("[retcon]  RNS 1.6.2 peers until the mint lands. The result is", flush=True)
        print("[retcon]  persisted and every later boot restores it instantly.", flush=True)
        print("[retcon] " + "-" * 68, flush=True)
        self._stamp_status = "stamp: minting (first boot — see console)"
        t = threading.Thread(target=self._await_mint, daemon=True, name="stamp-mint")
        t.start()

    def _await_mint(self):
        """Background: wait out the boot mint, persist the artifact.

        Prints a heartbeat every 30 s so a slow mint reads as progress, not
        as a hang. Runs forever only if the config disabled destination
        stamping — detected via the state staying NONE, announced once, and
        the thread exits (announces then fly unstamped by config choice).
        """
        started = time.monotonic()
        last_heartbeat = started
        none_seen = 0.0
        while True:
            try:
                state = self.r.destination_stamp_state(self.dest)
            except Exception as e:
                print(f"[retcon] stamp state query failed ({e}); giving up on persistence", flush=True)
                self._stamp_status = "stamp: unknown (state query failed)"
                return
            if state == STAMP_STATE_INSTALLED:
                stamp, value_fp = self.r.get_destination_stamp(self.dest)
                rec = {
                    "dest": self.dest.hash.hex(),
                    "stamp": stamp.hex(),
                    "value_fp": value_fp,
                    "minted_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
                    "note": "static PoW artifact for this destination hash; "
                            "verified on restore by libcrns against the public "
                            "material (crns ABI 2.6.0). Delete the identity file "
                            "=> new dest => delete this file too (it will be "
                            "rejected and re-minted automatically either way).",
                }
                os.makedirs(os.path.dirname(self._stamp_path), exist_ok=True)
                tmp = self._stamp_path + ".tmp"
                with open(tmp, "w", encoding="utf-8") as fout:
                    json.dump(rec, fout, indent=2)
                os.replace(tmp, self._stamp_path)
                took = int(time.monotonic() - started)
                self._stamp_status = f"stamp: installed (minted now in {took}s, persisted)"
                print(f"[retcon] destination stamp minted in {took}s and persisted to "
                      f"{self._stamp_path}.", flush=True)
                print("[retcon] announces now carry the stamp ext — visible to "
                      "enforcing RNS 1.6.2 peers.", flush=True)
                return
            if state == STAMP_STATE_FAILED:
                self._stamp_status = "stamp: mint FAILED (announces fly unstamped; reboot retries)"
                print("[retcon] destination stamp mint FAILED (deadline hit). Announces "
                      "fly unstamped — the 1.6.0 posture. A reboot retries the mint.", flush=True)
                return
            if state == STAMP_STATE_NONE:
                # Minting not armed (stamp_destinations off in config, or the
                # destination slipped past the mint-table cap). Announce it
                # once and stop watching; nothing will change on its own.
                if none_seen == 0.0:
                    none_seen = time.monotonic()
                elif time.monotonic() - none_seen > 5.0:
                    self._stamp_status = ("stamp: none (destination stamping not active "
                                          "— [stamps] stamp_destinations)")
                    print("[retcon] destination stamping is not active for this node "
                          "([stamps] stamp_destinations); announces fly unstamped.", flush=True)
                    return
            elif time.monotonic() - last_heartbeat > 30.0:
                elapsed = int(time.monotonic() - started)
                print(f"[retcon] still minting the destination stamp — {elapsed}s so far…", flush=True)
                last_heartbeat = time.monotonic()
            time.sleep(1.0)

    # -- announce feed ---------------------------------------------------

    def received_announce(self, announce):
        """Track heard LXMF peers so replies know when a path is fresh."""
        self._announced_peers[announce.destination_hash] = time.time()

    # -- mesh file send ---------------------------------------------------

    # A single DIRECT LXMF message tops out at the packed-message bound
    # (0xFFFF on hosted crns profiles). The packed wire adds the LXMF header,
    # signature and bin headers, so keep the file payload well under it.
    SENDFILE_MAX_BYTES = 0xF000

    def send_file(self, dest_hash: bytes, path: str, title: str = ""):
        """Send a small file to a peer over the mesh via send_direct.

        Uses the crns Link+Resource path (rns-wire Resources, auto-chained
        across 32 KiB segments), so the transfer is reliable and concludes —
        returns the DirectSend handle so the caller can wait on it.

        Bound: SENDFILE_MAX_BYTES of payload per message (the packed LXMF
        ceiling is 0xFFFF; overhead eats the difference). Larger files need
        chunking or the dashboard download path instead.
        """
        path = os.path.realpath(os.path.expanduser(path))
        size = os.path.getsize(path)
        if size > self.SENDFILE_MAX_BYTES:
            raise ValueError(
                f"{size} bytes exceeds the {self.SENDFILE_MAX_BYTES} "
                "send_direct file bound — use the dashboard download path"
            )
        with open(path, "rb") as fin:
            content = fin.read()
        send = self.r.send_direct(
            dest_hash,
            content=content,
            title=(title or os.path.basename(path)).encode()[:64],
        )
        return send

    # -- command handling --------------------------------------------------

    def process_command(self, message:bytes):
        command, *rest = message.decode(errors="replace").strip().split(" ", 1)
        args = rest[0] if rest else ""
        command = command.lower()

        if command == "status":
            result = ""
            # crnsd doesn't ship a probe responder yet; report what the
            # binding can see: our identity, known paths, announce count.
            try:
                ident_hash = self.r.identity_hash().hex()
            except Exception:
                ident_hash = "?"
            result += f"node identity: {ident_hash}\n"
            result += f"destinations: {len(self.r._registered)}\n"
            result += f"{self._stamp_status}\n"
            result += f"heard announces: {len(self._announced_peers)}\n"
            result += "rnsh is not available on the crns transport; use this console"
            return result
        elif command == "peers":
            # heard LXMF destinations with rough freshness — what an operator
            # needs to pick a target for sendfile
            if not self._announced_peers:
                return "no peers heard yet"
            lines = []
            for dest, heard_at in sorted(
                self._announced_peers.items(), key=lambda kv: -kv[1]
            ):
                age = max(0, int(time.time() - heard_at))
                lines.append(f"{dest.hex()} (heard {age}s ago)")
            return "\n".join(lines)
        elif command == "sendfile":
            # sendfile <dest_hash_hex> <path> [title] — push a small file to
            # a peer over the mesh (Link + rns-wire Resources).
            parts = args.split()
            if len(parts) < 2:
                return "usage: sendfile <dest_hash_hex> <path> [title]"
            dest_hex, fpath = parts[0], parts[1]
            title = parts[2] if len(parts) > 2 else ""
            try:
                dest = bytes.fromhex(dest_hex)
            except ValueError:
                return "destination hash must be 32 hex characters"
            if len(dest) != 16 and len(dest) != 32:
                return "destination hash must be 32 hex characters (16 or 32 bytes)"
            if not self.r.has_path(dest):
                self.r.request_path(dest)
                return "no path yet — path request sent; try again shortly"
            try:
                send = self.send_file(dest, fpath, title)
            except ValueError as e:
                return f"refused: {e}"
            except Exception as e:
                return f"send failed: {e}"
            status = send.wait(90)
            return f"transfer {status.name if hasattr(status, 'name') else status}"
        elif command == "btpan":
            # opt-in wireless console: bluez NAP + dnsmasq on br-bt. Not
            # enabled by default (pairing ceremony + no iPhone client).
            sub = args.strip().lower()
            if sub == "on":
                subprocess.Popen("sudo systemctl start retcon-bt-nap.service retcon-bt-dnsmasq.service", shell=True)
                return "BT PAN starting on br-bt (10.56.0.1/24). Pair, join the PAN, then browse retcon.local."
            elif sub == "off":
                subprocess.Popen("sudo systemctl stop retcon-bt-nap.service retcon-bt-dnsmasq.service", shell=True)
                return "BT PAN stopped."
            else:
                return "usage: btpan on|off"
        else:
            return ("Welcome to the RETCON LXMF admin interface. Possible commands are: \n"
                            "status\n"
                            "peers\n"
                            "sendfile <dest_hash_hex> <path> [title]  (push a small file over the mesh)\n"
                            "btpan on|off  (wireless console over bluetooth PAN; iPhones not supported)")

    def on_lxmf_recv(self, message):
        reply_hash = message.source_hash
        response = self.process_command(message.content)
        self._response_queue.append((reply_hash, response))

    # -- main loop ----------------------------------------------------------

    async def loop(self):
        # Announce immediately, then on the configured cadence.
        last_announce = 0.0
        app_data = pack_display_name_app_data(self.admin.name)

        while True:
            r_q = self._response_queue
            self._response_queue = []
            for reply_hash, text in r_q:
                if self.r.has_path(reply_hash):
                    try:
                        self.r.send(reply_hash, text.encode(), title=b"RETCON console")
                    except Exception as e:
                        print("send failed:", e)
                else:
                    self.r.request_path(reply_hash)
                    self._response_queue.append((reply_hash, text))

            # announce when it's time
            now = time.time()
            if now - last_announce > self.admin.announce_every:
                print("announcing again!")
                self.r.announce(self.dest, app_data=app_data)
                last_announce = now

            await asyncio.sleep(2)


if __name__ == "__main__":
    name = sys.argv[1]
    admin = RetconAdmin(name)
    lxmf_admin = LXMFAdminConsole(admin)

    asyncio.run(lxmf_admin.loop())