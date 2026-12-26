#!/usr/bin/env python3
"""MicroRETCON mock server — the HTTP API contract (docs/MICRORETCON-HTTP-API.md)
implemented against the LIVE crns binding on this host.

Mocks only the USB boundary, not the mesh: announces, peers, inbox and
send_direct round-trips are real. The SPA served here is byte-identical to
what the ESP32 serves from its FAT region, so the contract is proven before
any firmware exists. `GET /api/status` carries "mock": true so the UI can
badge it.

Zero-setup run (auto-writes a demo rns config — a UDP pair on loopback with
the quick 4.0 demo stamp costs — and forks a REAL second hosted node, the
"Operator Laptop" peer, so cross-process links and message round-trips are
exercised with no external setup):

    MICRO_STORAGE=/tmp/micro-storage python microretcon/ui/mock_server.py [node_name]

Against a real mesh instead: point MICRO_RETICULUM_CONFIG at a config dir
that already has a `config` file (e.g. ~/.reticulum on a Pi) and the mock
uses it verbatim, no demo config is written, and the built-in peer is
disabled (MICRO_PEER=auto; force it with MICRO_PEER=on, kill it with off).
Storage (identity / stamp / inbox / peers / config) lives under
microretcon/storage/ by default — the stand-ins for the device's NVS + FAT
regions — overridable with MICRO_* env vars.

The §164 destination stamp is persisted like utils/admin.py does: restored
instantly on boot, minted once per identity with a FIRST BOOT banner +
heartbeat when absent (the file is verified by the library against the
destination's public material — a file that outlived an identity change is
rejected and the mint runs again).
"""
import base64
import hashlib
import json
import os
import sys
import threading
import time

import msgpack
from flask import Flask, request, jsonify, send_from_directory

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
sys.path.insert(0, os.path.join(REPO_ROOT, "python_packages"))
from crns.errors import CallFailed  # noqa: E402 - python_packages first (see insert above)

CRNS_LIB_DIR = os.path.join(REPO_ROOT, "crns_lib")
if CRNS_LIB_DIR not in os.environ.get("CRNS_LIBRARY", ""):
    libs = sorted(os.listdir(CRNS_LIB_DIR)) if os.path.isdir(CRNS_LIB_DIR) else []
    if libs:
        # pick the highest ABI staged, not the lowest alphabetical (2.5.0 < 2.6.0)
        os.environ["CRNS_LIBRARY"] = os.path.join(CRNS_LIB_DIR, libs[-1])

STORAGE = os.path.abspath(os.environ.get("MICRO_STORAGE", os.path.join(REPO_ROOT, "microretcon", "storage")))
CONFIG_PATH = os.environ.get(
    "MICRO_CONFIG",
    os.path.join(STORAGE, "device.config"),
)  # a scratch copy under the storage dir — never the tracked profile template
UI_DIR = os.path.join(os.path.dirname(os.path.realpath(__file__)), "static")

SF_COMPRESSION = 0x00

# -- LXMF 1.3.2 announce app_data (byte-exact with LXMRouter.get_announce_app_data)


def pack_display_name_app_data(display_name: str) -> bytes:
    """peer_data as lxmf 1.3.2 packs it: display_name rides as utf-8 BYTES,
    stamp_cost None for a delivery destination, the trailing raw stamp_cost
    (None here). Byte-identical with utils/admin.py's copy."""
    return msgpack.packb(
        [display_name.encode("utf-8"), None, [SF_COMPRESSION], None],
        use_bin_type=True,
    )


def _load(path, default):
    try:
        with open(path) as fin:
            return json.load(fin)
    except (OSError, ValueError):
        return default


def _save(path, value):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as fout:
        json.dump(value, fout)
    os.replace(tmp, path)


def _file_hash(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()[:16]


INBOX_PATH = os.path.join(STORAGE, "inbox.json")
PEERS_PATH = os.path.join(STORAGE, "peers.json")
IDENTITY_PATH = os.path.join(STORAGE, "identity")
STAMP_PATH = os.path.join(STORAGE, "destination_stamp")  # §164, like utils/admin.py
INBOX_CAP = int(os.environ.get("MICRO_INBOX_CAP", "200"))
PER_PAGE = 20

# -- demo topology (used when the mock owns the rns config) ------------------

RNS_DIR = os.path.expanduser(os.environ.get("MICRO_RETICULUM_CONFIG", os.path.join(STORAGE, "rns")))
UDP_A = int(os.environ.get("MICRO_UDP_A", "42871"))  # the console node's side
UDP_B = int(os.environ.get("MICRO_UDP_B", "42872"))  # the built-in peer's side
PEER_MODE = os.environ.get("MICRO_PEER", "auto")  # auto | on | off
PEER_NAME = "Operator Laptop"
PEER_IDENTITY_PATH = os.path.join(STORAGE, "peer_identity")
PEER_STAMP_PATH = os.path.join(STORAGE, "peer_destination_stamp")
PEER_RNS_DIR = os.path.join(STORAGE, "peer_rns")
PEER_DEST_PATH = os.path.join(STORAGE, "peer.json")  # debugging record; UI reads announces

NODE_NAME = sys.argv[1] if len(sys.argv) > 1 else "MicroRETCON"
STARTED = time.time()

# -- crns host (what the ESP32 main() plays) ---------------------------------

from crns import (  # noqa: E402  (after env setup)
    Reticulum,
    AnnounceHandler,
    STAMP_STATE_NONE,
    STAMP_STATE_MINTING,
    STAMP_STATE_INSTALLED,
    STAMP_STATE_FAILED,
)

ret = None
dest = None
_peers = {}
_sends = {}  # handle hex -> DirectSend
_stamp_origin = None  # "restored" | "minted" | None — set by the provision path
_peer_pid = None

_STAMP_STATE_NAMES = {
    STAMP_STATE_NONE: "none",
    STAMP_STATE_MINTING: "minting",
    STAMP_STATE_INSTALLED: "installed",
    STAMP_STATE_FAILED: "failed",
}


def _peer_name_from_app_data(app_data: bytes):
    """LXMF peer_data: [display_name, stamp_cost, [SF], raw_cost] — pick the
    name. lxmf >= 1.3.2 packs display_name as utf-8 BYTES; older stacks and
    some clients pack a str — read either, 3- or 4-element."""
    try:
        data = msgpack.unpackb(app_data, raw=False)
        if isinstance(data, list) and data:
            name = data[0]
            if isinstance(name, bytes):
                return name.decode("utf-8", errors="replace")
            if isinstance(name, str):
                return name
    except Exception:
        pass
    return None


def _record_peer(announce) -> None:
    name = _peer_name_from_app_data(announce.app_data)
    _peers[announce.destination_hash.hex()] = {
        "name": name,
        "last_heard": time.time(),
        "hops": int(getattr(announce, "hops", -1)),
        "iface": f"iface{getattr(announce, 'iface_id', 0)}",
    }
    _save(PEERS_PATH, _peers)


def _on_inbound(message) -> None:
    inbox = _load(INBOX_PATH, {"messages": []})
    encoding = "utf-8"
    try:
        content = message.content.decode("utf-8")
    except UnicodeDecodeError:
        content = base64.b64encode(message.content).decode()
        encoding = "base64"
    inbox.setdefault("messages", []).insert(
        0,
        {
            "message_hash": message.message_hash.hex(),
            "source_hash": message.source_hash.hex(),
            "timestamp": message.timestamp,
            "title": message.title.decode(errors="replace"),
            "content_len": len(message.content),
            "content": content,
            "encoding": encoding,
            "delivery": "direct_resource",
        },
    )
    del inbox["messages"][INBOX_CAP:]
    _save(INBOX_PATH, inbox)


class PeerFeed(AnnounceHandler):
    """Feed /api/peers from every accepted announce."""

    def received_announce(self, announce) -> None:
        _record_peer(announce)


# -- §164: destination-stamp provisioning (shared with the forked peer) -----


def _restore_persisted_stamp(r, destination, path):
    """Load a persisted stamp file and install it. The library verifies the
    artifact against the destination's PUBLIC material — a file that outlived
    an identity change or a corrupted file is rejected here. Returns
    (True, minted_at) or (False, reason)."""
    if not os.path.exists(path):
        return False, "no persisted stamp"
    try:
        with open(path, "r", encoding="utf-8") as fin:
            rec = json.load(fin)
        stamp = bytes.fromhex(rec["stamp"])
        value_fp = int(rec["value_fp"])
        if bytes.fromhex(rec["dest"]) != destination.hash:
            raise ValueError("file is for a different destination (identity changed?)")
        r.install_destination_stamp(destination, stamp, value_fp)
        return True, rec.get("minted_at", "unknown date")
    except Exception as e:
        return False, str(e)


def _persist_stamp(r, destination, path):
    stamp, value_fp = r.get_destination_stamp(destination)
    rec = {
        "dest": destination.hash.hex(),
        "stamp": stamp.hex(),
        "value_fp": value_fp,
        "minted_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "note": "static PoW artifact for this destination hash; verified on "
                "restore by libcrns against the public material (crns ABI "
                "2.6.0). Delete the identity file => new dest => delete this "
                "file too (it will be rejected and re-minted either way).",
    }
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fout:
        json.dump(rec, fout, indent=2)
    os.replace(tmp, path)


def _await_stamp(r, destination, path, label, heartbeat_s=30.0):
    """Poll the boot mint until it lands, persist the artifact. Prints a
    heartbeat so a slow mint reads as progress, not a hang. Returns the
    final state name."""
    started = time.monotonic()
    last_heartbeat = started
    none_seen = 0.0
    while True:
        state = r.destination_stamp_state(destination)
        if state == STAMP_STATE_INSTALLED:
            _persist_stamp(r, destination, path)
            took = int(time.monotonic() - started)
            print(f"[{label}] destination stamp minted in {took}s and persisted to {path}.", flush=True)
            return "installed"
        if state == STAMP_STATE_FAILED:
            print(f"[{label}] destination stamp mint FAILED (deadline hit). A restart retries.", flush=True)
            return "failed"
        if state == STAMP_STATE_NONE:
            # stamping not armed ([stamps] stamp_destinations off) — say so once
            if none_seen == 0.0:
                none_seen = time.monotonic()
            elif time.monotonic() - none_seen > 5.0:
                print(f"[{label}] destination stamping is not active ([stamps] "
                      "stamp_destinations); announces fly unstamped.", flush=True)
                return "none"
        elif time.monotonic() - last_heartbeat > heartbeat_s:
            elapsed = int(time.monotonic() - started)
            print(f"[{label}] still minting the destination stamp — {elapsed}s so far…", flush=True)
            last_heartbeat = time.monotonic()
        time.sleep(1.0)


def _provision_stamp() -> None:
    """Mint once, restore forever (crns ABI 2.6.0 persistence seam)."""
    global _stamp_origin
    ok, info = _restore_persisted_stamp(ret, dest, STAMP_PATH)
    if ok:
        _stamp_origin = "restored"
        print(f"[mock] destination stamp restored from {STAMP_PATH} (minted {info}).", flush=True)
        print("[mock] announces carry the stamp ext immediately, no mint needed.", flush=True)
        return
    if info != "no persisted stamp":
        print(f"[mock] persisted stamp unusable ({info}); falling back to minting.", flush=True)

    # First boot: the boot mint is armed by [stamps] and already running on
    # the host loop. Tell the operator what is happening — a first boot spends
    # real seconds here and must not look like a hang — then persist + re-
    # announce once it lands (the early unstamped announce only carried to
    # non-enforcing peers).
    print("[mock] " + "-" * 68, flush=True)
    print("[mock]  FIRST BOOT for this identity: minting the destination", flush=True)
    print("[mock]  stamp — a one-time proof-of-work (the [stamps]", flush=True)
    print("[mock]  destination_value cost; the demo config uses the quick", flush=True)
    print("[mock]  4.0 bits; a real profile mints at 25.0, ~1–3 min).", flush=True)
    print("[mock]  The console is already UP: the UI works now. Only this", flush=True)
    print("[mock]  node's announces stay invisible to enforcing RNS 1.6.2", flush=True)
    print("[mock]  peers until the mint lands. The result is persisted and", flush=True)
    print("[mock]  every later boot restores it instantly.", flush=True)
    print("[mock] " + "-" * 68, flush=True)

    def _mint_thread():
        global _stamp_origin
        outcome = _await_stamp(ret, dest, STAMP_PATH, "mock")
        if outcome == "installed":
            _stamp_origin = "minted"
            try:
                ret.announce(dest, app_data=pack_display_name_app_data(NODE_NAME))
                print("[mock] re-announced with the stamp ext — visible to "
                      "enforcing RNS 1.6.2 peers now.", flush=True)
            except Exception as e:
                print(f"[mock] post-mint re-announce failed: {e}", flush=True)

    threading.Thread(target=_mint_thread, daemon=True, name="stamp-mint").start()


# -- demo config + the built-in cross-process peer ---------------------------


def _demo_config(listen_port, forward_port) -> str:
    return (
        "# microretcon demo config — auto-written; replace with a real profile "
        "to join a real mesh (this line is how the mock knows it owns the topology)\n"
        "[reticulum]\nenable_transport = no\n"
        "[stamps]\nenforce_stamps = true\ndestination_value = 4.0\n"
        "destination_cost = 4.0\nlr_cost = 4.0\n"
        "[logging]\nloglevel = 2\n"
        "[interfaces]\n  [[demo_udp]]\n    type = UdpInterface\n    enabled = yes\n"
        f"    listen_ip = 127.0.0.1\n    listen_port = {listen_port}\n"
        f"    forward_ip = 127.0.0.1\n    forward_port = {forward_port}\n"
    )


def _ensure_demo_config() -> bool:
    """Zero-setup: when the config dir has no config file, write the demo
    UDP pair (console <-> built-in peer) at the quick 4.0 stamp cost.
    Returns True iff we own the demo topology (=> built-in peer defaults on)
    — the first line's demo signature marks an earlier auto-write as ours,
    while a config the user put there (a real profile) turns the peer off."""
    cfg = os.path.join(RNS_DIR, "config")
    if os.path.exists(cfg):
        try:
            with open(cfg) as fin:
                first_line = fin.readline()
        except OSError:
            return False
        return "microretcon demo config" in first_line
    os.makedirs(RNS_DIR, exist_ok=True)
    with open(cfg, "w") as fout:
        fout.write(_demo_config(UDP_A, UDP_B))
    print(f"[mock] demo rns config written to {cfg} (UDP pair {UDP_A}<->{UDP_B}).", flush=True)
    return True


def _peer_loop(parent_pid: int) -> None:
    """The forked child: a REAL second hosted crns node — the "Operator
    Laptop". Announces with the 1.3.2 peer_data, replies to every inbound
    message (via the queue + send-from-loop-thread discipline — never a
    nested submit inside the inbound callback), re-announces every 30 s,
    and exits when the parent dies.

    This replaces the pre-2.6.0-era workaround where the "peer" was a second
    destination on the same node: cross-process multi-host delivery was
    proven stalled then; the crns 2.6.0 stack completes cross-process links
    (announces, paths, link establishment, LXMF delivery — pinned live
    during the §164 round), so the mock now exercises the real thing."""
    label = "peer"
    cfg = os.path.join(PEER_RNS_DIR, "config")
    os.makedirs(PEER_RNS_DIR, exist_ok=True)
    with open(cfg, "w") as fout:
        fout.write(_demo_config(UDP_B, UDP_A))

    r = Reticulum(PEER_RNS_DIR)
    peer_dest = r.register_destination("lxmf.delivery", identity_file=PEER_IDENTITY_PATH)
    _save(PEER_DEST_PATH, {"dest_hash": peer_dest.hash.hex(), "name": PEER_NAME})

    replies = []  # (source_hash, content_bytes) — drained on the loop below

    def on_inbound(message) -> None:
        try:
            echo = message.content.decode("utf-8", errors="replace")
        except Exception:
            echo = f"({len(message.content)} bytes)"
        replies.append(
            (bytes(message.source_hash), f"ack from {PEER_NAME}: received “{echo[:120]}”".encode())
        )

    r.set_inbound_handler(on_inbound, destination=peer_dest)
    r.start()

    # §164 for the peer too: restore instantly if we minted before, else
    # wait out the mint BEFORE announcing so the enforcing console accepts it
    ok, info = _restore_persisted_stamp(r, peer_dest, PEER_STAMP_PATH)
    if ok:
        print(f"[{label}] stamp restored (minted {info}).", flush=True)
    elif info != "no persisted stamp":
        print(f"[{label}] persisted stamp unusable ({info}); re-minting.", flush=True)
    else:
        _await_stamp(r, peer_dest, PEER_STAMP_PATH, label)

    r.announce(peer_dest, app_data=pack_display_name_app_data(PEER_NAME))
    print(f"[{label}] up — {PEER_NAME}, dest {peer_dest.hash.hex()}", flush=True)
    last_announce = time.time()
    while True:
        if os.getppid() != parent_pid:  # the mock died; don't linger
            os._exit(0)
        queue, replies = replies, []
        for source_hash, content in queue:
            if r.has_path(source_hash):
                try:
                    r.send(source_hash, content, title=PEER_NAME.encode())
                except Exception as e:
                    print(f"[{label}] reply send failed: {e}", flush=True)
            else:
                replies.append((source_hash, content))  # retry next pass
                r.request_path(source_hash)
        if time.time() - last_announce > 30.0:
            r.announce(peer_dest, app_data=pack_display_name_app_data(PEER_NAME))
            last_announce = time.time()
        time.sleep(1.0)


def start_device() -> None:
    """Bring crns up + (in demo topology) fork the real Operator Laptop peer."""
    global ret, dest, _peer_pid
    os.makedirs(STORAGE, exist_ok=True)
    demo_owned = _ensure_demo_config()
    ret = Reticulum(RNS_DIR)
    dest = ret.register_destination("lxmf.delivery", identity_file=IDENTITY_PATH)
    ret.set_inbound_handler(_on_inbound, destination=dest)
    ret.register_announce_handler(PeerFeed())
    ret.start()
    # the early announce carries to non-enforcing peers immediately; the
    # post-mint re-announce (below) carries the stamp to enforcing ones
    ret.announce(dest, app_data=pack_display_name_app_data(NODE_NAME))
    _provision_stamp()

    want_peer = {
        "on": True,
        "off": False,
    }.get(PEER_MODE, demo_owned)
    if want_peer:
        pid = os.fork()
        if pid == 0:
            # child: never runs flask; the inherited parent host + its fds
            # are never touched (its own Reticulum + sockets are fresh)
            try:
                _peer_loop(os.getppid())
            except BaseException:
                import traceback

                traceback.print_exc()
            finally:
                os._exit(0)
        _peer_pid = pid
        print(f"[mock] built-in peer forked (pid {pid}) — a real second hosted "
              "node over the demo UDP pair.", flush=True)
    else:
        print("[mock] built-in peer disabled (MICRO_PEER); peers come from the "
              "mesh this config reaches.", flush=True)
    print(f"[mock] device dest = {dest.hash.hex()}", flush=True)


# -- the API (docs/MICRORETCON-HTTP-API.md §2) --------------------------------

app = Flask("microretcon", static_folder=UI_DIR, static_url_path="/files")


def _error(code: str, message: str, http: int):
    resp = jsonify({"status": "error", "error": {"code": code, "message": message}})
    resp.status_code = http
    return resp


def _config_text() -> str:
    try:
        with open(CONFIG_PATH) as fin:
            return fin.read()
    except OSError:
        return ""


def _stamp_payload() -> dict:
    try:
        state = _STAMP_STATE_NAMES.get(ret.destination_stamp_state(dest), "unknown")
    except Exception:
        state = "unknown"
    return {"state": state, "origin": _stamp_origin}


def _status() -> dict:
    inbox = _load(INBOX_PATH, {"messages": []})
    return {
        "node_name": NODE_NAME,
        "identity_hash": ret.identity_hash().hex(),
        "identity_location": "device",
        "mode": os.environ.get("MICRO_MODE", "client"),
        "transport_enabled": False,
        "firmware": "mock-0.2.0",
        "config_hash": _file_hash(_config_text()),
        "interfaces": [
            {"name": "espnow0", "type": "EspNowInterface", "online": True, "mtu": 1450},
        ],
        "uptime_s": int(time.time() - STARTED),
        "storage": {"inbox_messages": len(inbox.get("messages", [])), "inbox_cap": INBOX_CAP},
        "stamp": _stamp_payload(),  # §164: "minting" on a first boot, then "installed"
        "mock": True,
    }


def _peers_payload() -> dict:
    now = time.time()
    peers = []
    for dest_hex, info in _peers.items():
        peers.append(
            {
                "dest_hash": dest_hex,
                "name": info.get("name"),
                "last_heard": info.get("last_heard"),
                "age_s": max(0, int(now - info.get("last_heard", now))),
                "hops": info.get("hops", -1),
                "has_path": ret.has_path(bytes.fromhex(dest_hex)),
                "iface": info.get("iface", "espnow0"),
            }
        )
    peers.sort(key=lambda p: -p["last_heard"])
    return {"peers": peers}


@app.route("/")
def index():
    return send_from_directory(UI_DIR, "index.html")


@app.route("/files/<path:filename>")
def files(path):
    return send_from_directory(UI_DIR, path)


@app.route("/api/status")
def api_status():
    return jsonify(_status())


@app.route("/api/peers")
def api_peers():
    return jsonify(_peers_payload())


@app.route("/api/inbox")
def api_inbox():
    try:
        page = max(0, int(request.args.get("page", 0)))
    except ValueError:
        page = 0
    messages = _load(INBOX_PATH, {"messages": []}).get("messages", [])
    return jsonify(
        {
            "messages": messages[page * PER_PAGE : (page + 1) * PER_PAGE],
            "page": page,
            "has_more": len(messages) > (page + 1) * PER_PAGE,
        }
    )


@app.route("/api/inbox/<message_hash>")
def api_inbox_one(message_hash):
    for msg in _load(INBOX_PATH, {"messages": []}).get("messages", []):
        if msg["message_hash"] == message_hash:
            return jsonify(msg)
    return _error("not_found", "no such message", 404)


@app.route("/api/send", methods=["POST"])
def api_send():
    post = request.get_json(force=True, silent=True) or {}
    try:
        dest_bytes = bytes.fromhex(post.get("dest", ""))
    except ValueError:
        return _error("bad_dest", "dest must be hex (32 hex chars / 16 bytes)", 400)
    if len(dest_bytes) != 16:
        return _error("bad_dest", "dest must be 16 bytes (32 hex chars)", 400)
    if dest_bytes in set(ret._registered.values()):
        # a node has no path to itself — this is the device's own destination
        return _error("bad_dest", "destination is this device's own — pick a peer", 400)
    try:
        no_path = not ret.has_path(dest_bytes)
    except CallFailed as exc:
        # the binding's _as_hash refuses any non-16-byte hash — the API
        # contract says bad dest is a 400, not a 500
        return _error("bad_dest", f"dest rejected: {exc}", 400)
    if no_path:
        ret.request_path(dest_bytes)
        return _error("no_path", "no path yet — path request sent, retry shortly", 409)
    if "content_b64" in post:
        try:
            content = base64.b64decode(post["content_b64"])
        except Exception:
            return _error("bad_content", "content_b64 must be base64", 400)
    else:
        content = post.get("content", "").encode()
    title = str(post.get("title", ""))[:64]
    # Packed-bound check, same as send_direct does client-side — every path
    # enforces the same message ceiling.
    packed_len = len(title.encode()) + len(content)
    if packed_len > ret._PACKED_MAX:
        return _error(
            "too_large",
            f"{packed_len} bytes of payload exceeds the {ret._PACKED_MAX} "
            "packed-message bound",
            413,
        )
    try:
        send = ret.send_direct(dest_bytes, content=content, title=title.encode())
    except Exception as exc:
        # the packed-bound refusal arrives as TooLarge; surface it as 413
        return _error("too_large", str(exc), 413)
    handle = send.message_id.hex()
    _sends[handle] = send
    return jsonify({"handle": handle, "status": "queued"}), 201


@app.route("/api/send/<handle>")
def api_send_status(handle):
    send = _sends.get(handle)
    if send is None:
        return _error("not_found", "no such send handle", 404)
    if not send.done:
        return jsonify({"handle": handle, "status": "queued"})
    return jsonify({"handle": handle, "status": send.status})


@app.route("/api/config", methods=["GET"])
def api_config_get():
    text = _config_text()
    return jsonify({"config": text, "hash": _file_hash(text)})


@app.route("/api/config", methods=["PUT"])
def api_config_put():
    post = request.get_json(force=True, silent=True) or {}
    text = post.get("config")
    if not isinstance(text, str) or not text.strip():
        return _error("parse", "config must be a non-empty string", 400)
    try:
        from configobj import ConfigObj

        parsed = ConfigObj(text.splitlines(), interpolation=False)
        if not parsed:
            raise ValueError("empty config")
    except Exception as exc:
        return _error("parse", f"config parse failed: {exc}", 400)
    with open(CONFIG_PATH, "w") as fout:
        fout.write(text)
    return jsonify(
        {"message": "config applied live", "status": "ok", "hash": _file_hash(_config_text())}
    )


@app.route("/api/peers/<dest_hex>/request_path", methods=["POST"])
def api_request_path(dest_hex):
    try:
        dest_bytes = bytes.fromhex(dest_hex)
    except ValueError:
        return _error("bad_dest", "dest must be hex", 400)
    ret.request_path(dest_bytes)
    return jsonify({"requested": True})


@app.route("/api/announce", methods=["POST"])
def api_announce():
    ret.announce(dest, app_data=pack_display_name_app_data(NODE_NAME))
    return jsonify({"announced": True})


@app.route("/api/debug/tick", methods=["POST"])
def api_debug_tick():
    ret.submit(ret._outbound_tick)
    return jsonify({"ticked": True})


@app.route("/api/debug/sends", methods=["GET"])
def api_debug_sends():
    with ret._outbound_lock:
        return jsonify({"pending": [h.hex() for h in ret._pending_sends.keys()]})


@app.route("/api/reboot", methods=["POST"])
def api_reboot():
    post = request.get_json(force=True, silent=True) or {}
    if post.get("confirm") != "reboot":
        return _error("bad_request", 'must POST {"confirm":"reboot"}', 400)
    return jsonify({"message": "mock server: reboot is a no-op", "status": "ok"})


if __name__ == "__main__":
    start_device()
    PORT = int(os.environ.get("MICRO_PORT", "8099"))
    BIND_HOST = os.environ.get("MICRO_BIND", "0.0.0.0")
    app.run(host=BIND_HOST, port=PORT, threaded=True)
