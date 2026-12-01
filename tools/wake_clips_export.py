#!/usr/bin/env python3
"""Download a LibreEcho device's wake training clips into a training folder.

The device keeps short 16 kHz mono WAV clips when the owner switches it on in
the control centre (Privacy > Wake word training clips):

  near  a near miss: speech that almost matched the wake word
  wake  an accepted wake, including false wakes
  pos   labelled "That was the wake word"
  neg   labelled "Not the wake word"

This tool sorts them into the layout wake word trainers expect:

  <out>/positive/   labelled wake word clips (real voices for the positive set)
  <out>/negative/   labelled false wakes and other negatives
  <out>/unlabelled/near/  near misses nobody has labelled yet
  <out>/unlabelled/wake/  accepted wakes nobody has labelled yet

Unlabelled clips are never guessed into positive/ or negative/ unless asked:
--near-as-negative files unlabelled near misses as negatives, which is
usually right because they stayed under the detection threshold, but a near
miss can also be a real wake the model missed, so listen first when you can.

Files are named <device>-<clip id>.wav, so clips from several Echos can share
one folder; a clip that is already in the folder is skipped. Pass --delete to
remove each clip from the device once it is safely written.

Credentials come from the environment, never the command line, and are never
printed:

  LIBREECHO_URL       e.g. http://192.0.2.10:8080
  LIBREECHO_USERNAME
  LIBREECHO_PASSWORD

Example
-------
  LIBREECHO_URL=http://192.0.2.10:8080 LIBREECHO_USERNAME=someone \\
  LIBREECHO_PASSWORD=... python3 tools/wake_clips_export.py \\
      --device kitchen --out ~/wake-data/hey-subtlety
"""

import argparse
import json
import os
import re
import sys
import urllib.error
import urllib.request

CLIP_ID = re.compile(r"^[a-z]{1,8}-[0-9]{10}-[0-9]{4}$")
DEVICE = re.compile(r"^[A-Za-z0-9_.-]{1,32}$")


def request(url, path, token=None, csrf=None, method="GET", body=None, timeout=30):
    req = urllib.request.Request(f"{url}/api/v1/{path}", method=method)
    req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    if csrf:
        req.add_header("X-LibreEcho-CSRF", csrf)
    data = json.dumps(body).encode() if body is not None else None
    with urllib.request.urlopen(req, data, timeout=timeout) as r:
        return r.read()


def api(url, path, **kwargs):
    return json.loads(request(url, path, **kwargs) or b"{}")


def login(url, username, password):
    """CSRF first: the login route rejects a request without it."""
    csrf = api(url, "config")["data"]["csrf_token"]
    out = api(url, "auth/login", csrf=csrf, method="POST",
              body={"username": username, "password": password})
    token = (out.get("data") or {}).get("token")
    if not token:
        raise SystemExit("login failed (check LIBREECHO_USERNAME/PASSWORD)")
    return token, csrf


def destination(kind, near_as_negative):
    if kind == "pos":
        return "positive"
    if kind == "neg":
        return "negative"
    if kind == "near" and near_as_negative:
        return "negative"
    if kind in ("near", "wake"):
        return os.path.join("unlabelled", kind)
    return None


def write_atomic(path, data):
    temporary = path + ".part"
    with open(temporary, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(temporary, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--out", required=True, help="training folder to fill")
    parser.add_argument("--device", default="echo",
                        help="short device name used as the file prefix (default: echo)")
    parser.add_argument("--near-as-negative", action="store_true",
                        help="file unlabelled near misses under negative/")
    parser.add_argument("--delete", action="store_true",
                        help="delete each clip from the device after it is saved")
    args = parser.parse_args()

    url = os.environ.get("LIBREECHO_URL", "").rstrip("/")
    if not url:
        raise SystemExit("LIBREECHO_URL is not set")
    if not DEVICE.match(args.device):
        raise SystemExit("--device may only use letters, digits, '.', '_' and '-'")
    token = csrf = None
    if os.environ.get("LIBREECHO_USERNAME"):
        token, csrf = login(url, os.environ["LIBREECHO_USERNAME"],
                            os.environ.get("LIBREECHO_PASSWORD", ""))
    else:
        csrf = api(url, "config")["data"]["csrf_token"]

    listing = api(url, "voice/clips", token=token)["data"]
    counts = {}
    skipped = 0
    for clip in listing.get("clips", []):
        clip_id, kind = clip.get("id", ""), clip.get("kind", "")
        if not CLIP_ID.match(clip_id):
            continue
        folder = destination(kind, args.near_as_negative)
        if folder is None:
            continue
        target_dir = os.path.join(os.path.expanduser(args.out), folder)
        os.makedirs(target_dir, exist_ok=True)
        target = os.path.join(target_dir, f"{args.device}-{clip_id}.wav")
        if os.path.exists(target):
            skipped += 1
        else:
            try:
                data = request(url, f"voice/clips/{clip_id}", token=token)
            except urllib.error.HTTPError as error:
                if error.code == 404:  # evicted or deleted since the listing
                    continue
                raise
            if data[:4] != b"RIFF":
                print(f"skipping {clip_id}: not a WAV", file=sys.stderr)
                continue
            write_atomic(target, data)
            counts[folder] = counts.get(folder, 0) + 1
        if args.delete:
            try:
                request(url, f"voice/clips/{clip_id}", token=token, csrf=csrf,
                        method="DELETE")
            except urllib.error.HTTPError as error:
                if error.code != 404:
                    raise

    for folder in sorted(counts):
        print(f"{folder}: {counts[folder]} new")
    if skipped:
        print(f"already present: {skipped}")
    if not counts and not skipped:
        print("no clips on the device")
    return 0


if __name__ == "__main__":
    sys.exit(main())
