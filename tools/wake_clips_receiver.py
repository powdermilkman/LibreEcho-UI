#!/usr/bin/env python3
"""Receive wake training clips that LibreEcho Echos upload, and file them.

Run this on a Mac, NAS or any machine the Echos can reach, then enter its
address in each Echo's control centre (Privacy > Wake word training clips >
Upload server) as http://<this machine>:<port>/clips, with the same token.

Clips are filed the way wake word trainers expect, and the way
tools/wake_clips_export.py files them:

  <out>/positive/           clips labelled "That was the wake word"
  <out>/negative/           clips labelled "Not the wake word"
  <out>/unlabelled/near/    near misses nobody has labelled yet
  <out>/unlabelled/wake/    accepted wakes nobody has labelled yet

Echos send each clip as a raw audio/wav body with its id in X-LibreEcho-Clip
and the Echo's name in X-LibreEcho-Device (multipart/form-data with clip, id
and device fields from older builds is accepted too).

Each file is named <device>-<clip id>.wav. When a clip is relabelled on an
Echo, it is uploaded again under its new id and the older copy is removed, so
every clip lives in exactly one folder.

The token comes from the environment, never the command line:

  WAKE_CLIPS_TOKEN=<token> python3 tools/wake_clips_receiver.py \\
      --out ~/wake-data/hey-subtlety --port 8765

Without a token, any device on the network can upload; the receiver says so
when it starts. It uses only the Python standard library.
"""

import argparse
import email.parser
import email.policy
import hmac
import http.server
import os
import re
import sys
import threading

CLIP_ID = re.compile(r"^(?P<kind>[a-z]{1,8})-(?P<stamp>[0-9]{10}-[0-9]{4})$")
DEVICE = re.compile(r"^[A-Za-z0-9_.-]{1,32}$")
FOLDERS = {
    "pos": "positive",
    "neg": "negative",
    "near": os.path.join("unlabelled", "near"),
    "wake": os.path.join("unlabelled", "wake"),
}
MAX_BODY = 1024 * 1024  # a clip is at most 64 KiB of PCM plus a header
LOCK = threading.Lock()


def parse_form(content_type, body):
    """Split a multipart/form-data body into {name: (filename, bytes)}."""
    message = email.parser.BytesParser(policy=email.policy.HTTP).parsebytes(
        b"Content-Type: " + content_type.encode("latin-1") + b"\r\n\r\n" + body)
    if not message.is_multipart():
        return None
    fields = {}
    for part in message.iter_parts():
        name = part.get_param("name", header="content-disposition")
        if name:
            fields[name] = (part.get_filename(), part.get_payload(decode=True) or b"")
    return fields


def file_clip(out, device, clip_id, data):
    match = CLIP_ID.match(clip_id)
    folder = FOLDERS.get(match.group("kind"))
    stamp = match.group("stamp")
    name = f"{device}-{clip_id}.wav"
    target_dir = os.path.join(out, folder)
    with LOCK:
        os.makedirs(target_dir, exist_ok=True)
        target = os.path.join(target_dir, name)
        temporary = target + ".part"
        with open(temporary, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary, target)
        # A relabelled clip keeps its time and sequence: drop older copies.
        for kind, other in FOLDERS.items():
            stale = os.path.join(out, other, f"{device}-{kind}-{stamp}.wav")
            if stale != target and os.path.exists(stale):
                os.remove(stale)
    return os.path.join(folder, name)


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "LibreEchoClipReceiver/1"

    def reply(self, code, text):
        body = (text + "\n").encode()
        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.reply(200, "LibreEcho wake clip receiver: POST clips to this address")

    def do_POST(self):
        token = self.server.token
        if token:
            sent = self.headers.get("Authorization", "")
            if not hmac.compare_digest(sent.encode(), f"Bearer {token}".encode()):
                self.reply(401, "wrong or missing token")
                return
        try:
            length = int(self.headers.get("Content-Length", ""))
        except ValueError:
            self.reply(411, "Content-Length required")
            return
        if length <= 0 or length > MAX_BODY:
            self.reply(413, "clip too large")
            return
        content_type = self.headers.get("Content-Type", "")
        body = self.rfile.read(length)
        if content_type.startswith("multipart/form-data"):
            fields = parse_form(content_type, body)
            if not fields or "clip" not in fields or "id" not in fields:
                self.reply(400, "expected clip and id fields")
                return
            clip_id = fields["id"][1].decode("ascii", "replace").strip()
            device = (fields.get("device", (None, b""))[1].decode("ascii", "replace").strip()
                      or self.headers.get("X-LibreEcho-Device", "echo"))
            data = fields["clip"][1]
        elif content_type.split(";")[0].strip() in ("audio/wav", "audio/x-wav", "application/octet-stream"):
            clip_id = self.headers.get("X-LibreEcho-Clip", "").strip()
            device = self.headers.get("X-LibreEcho-Device", "").strip() or "echo"
            data = body
        else:
            self.reply(415, "expected audio/wav or multipart/form-data")
            return
        match = CLIP_ID.match(clip_id)
        if not match or match.group("kind") not in FOLDERS or not DEVICE.match(device):
            self.reply(400, "bad clip id or device name")
            return
        if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
            self.reply(400, "clip is not a WAV file")
            return
        where = file_clip(self.server.out, device, clip_id, data)
        if not self.server.quiet:
            print(f"saved {where}", flush=True)
        self.reply(200, "saved")

    def log_message(self, format, *args):
        if not self.server.quiet:
            sys.stderr.write("%s - %s\n" % (self.address_string(), format % args))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--out", required=True, help="training folder to fill")
    parser.add_argument("--port", type=int, default=8765, help="port to listen on (default 8765)")
    parser.add_argument("--bind", default="0.0.0.0", help="address to listen on (default all)")
    parser.add_argument("--quiet", action="store_true", help="do not log each request")
    args = parser.parse_args()

    server = http.server.ThreadingHTTPServer((args.bind, args.port), Handler)
    server.out = os.path.abspath(os.path.expanduser(args.out))
    server.token = os.environ.get("WAKE_CLIPS_TOKEN", "")
    server.quiet = args.quiet
    os.makedirs(server.out, exist_ok=True)
    if not server.token:
        print("warning: WAKE_CLIPS_TOKEN is not set, so any device on the network can upload",
              file=sys.stderr, flush=True)
    print(f"receiving wake clips on port {server.server_address[1]} into {server.out}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
