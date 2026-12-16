#!/usr/bin/env python3
"""Caption images through llama-server with a durable file workspace.

Parity target for the nrvna caption benchmark: submit without a server,
durable ready/processing/output/failed state, orphan recovery with a retry
ceiling, failure records, atomic publication, and tags.
"""
import base64
import json
import os
import shutil
import sys
import time
import urllib.request

PROMPT = "Describe the image in one short sentence."
RETRY_CEILING = 3
DIRS = ("input/ready", "processing", "output", "failed")


def path(ws, *parts):
    return os.path.join(ws, *parts)


def write_text(dest, text):
    tmp = dest + ".tmp"
    with open(tmp, "w") as handle:
        handle.write(text)
    os.replace(tmp, dest)


def read_meta(job_dir):
    with open(os.path.join(job_dir, "meta.json")) as handle:
        return json.load(handle)


def save_meta(job_dir, meta):
    write_text(os.path.join(job_dir, "meta.json"), json.dumps(meta, sort_keys=True))


def init_workspace(ws):
    for name in DIRS:
        os.makedirs(path(ws, name), exist_ok=True)


def job_id():
    return f"{time.time_ns()}_{os.getpid()}_{os.urandom(2).hex()}"


def submit(ws, images, tag):
    init_workspace(ws)
    for image in images:
        jid = job_id()
        job_dir = path(ws, "input", "ready", jid)
        os.makedirs(job_dir)
        meta = {
            "image": os.path.abspath(image),
            "prompt": PROMPT,
            "tag": tag,
            "recovery_attempts": 0,
        }
        write_text(os.path.join(job_dir, "prompt.txt"), PROMPT)
        save_meta(job_dir, meta)
        print(jid)


def recover(ws):
    processing = path(ws, "processing")
    for jid in sorted(os.listdir(processing)):
        job_dir = os.path.join(processing, jid)
        if not os.path.isdir(job_dir):
            continue
        meta = read_meta(job_dir)
        meta["recovery_attempts"] = meta.get("recovery_attempts", 0) + 1
        save_meta(job_dir, meta)
        if meta["recovery_attempts"] > RETRY_CEILING:
            dest = path(ws, "failed", jid)
            shutil.move(job_dir, dest)
            write_text(os.path.join(dest, "error.txt"), "recovery ceiling reached")
        else:
            shutil.move(job_dir, path(ws, "input", "ready", jid))
            print(f"recovered {jid}", file=sys.stderr)


def request_caption(base_url, image):
    with open(image, "rb") as handle:
        encoded = base64.b64encode(handle.read()).decode()
    body = {
        "messages": [
            {
                "role": "user",
                "content": [
                    {"type": "text", "text": PROMPT},
                    {
                        "type": "image_url",
                        "image_url": {"url": "data:image/jpeg;base64," + encoded},
                    },
                ],
            }
        ]
    }
    request = urllib.request.Request(
        base_url.rstrip("/") + "/v1/chat/completions",
        data=json.dumps(body).encode(),
        headers={"Content-Type": "application/json"},
    )
    with urllib.request.urlopen(request, timeout=600) as response:
        data = json.load(response)
    return data["choices"][0]["message"]["content"].strip()


def process(ws, base_url):
    init_workspace(ws)
    recover(ws)
    ready = path(ws, "input", "ready")
    failed_count = 0
    for jid in sorted(os.listdir(ready)):
        job_dir = os.path.join(ready, jid)
        if not os.path.isdir(job_dir):
            continue
        meta = read_meta(job_dir)
        claimed = path(ws, "processing", jid)
        shutil.move(job_dir, claimed)
        try:
            caption = request_caption(base_url, meta["image"])
            done = path(ws, "output", jid)
            shutil.move(claimed, done)
            write_text(os.path.join(done, "result.txt"), caption + "\n")
            print(f"{jid} done", file=sys.stderr)
        except Exception as exc:
            dest = path(ws, "failed", jid)
            shutil.move(claimed, dest)
            write_text(os.path.join(dest, "error.txt"), str(exc))
            print(f"{jid} failed", file=sys.stderr)
            failed_count += 1
    return 1 if failed_count else 0


def status(ws):
    for name in DIRS:
        base = path(ws, name)
        entries = sorted(os.listdir(base)) if os.path.isdir(base) else []
        for jid in entries:
            job_dir = os.path.join(base, jid)
            if os.path.isdir(job_dir):
                tag = read_meta(job_dir).get("tag", "")
                print(f"{name}/{jid} tag={tag}")


def read_job(ws, jid):
    for name, artifact in (("output", "result.txt"), ("failed", "error.txt")):
        candidate = path(ws, name, jid, artifact)
        if os.path.isfile(candidate):
            with open(candidate) as handle:
                sys.stdout.write(handle.read())


def main():
    if len(sys.argv) < 3:
        print("usage: caption-parity.py submit WS [--tag T] IMG... | process WS URL | status WS | read WS ID")
        return 2
    command = sys.argv[1]
    if command == "submit":
        ws, tag, images = sys.argv[2], "", []
        args = sys.argv[3:]
        index = 0
        while index < len(args):
            if args[index] == "--tag" and index + 1 < len(args):
                tag = args[index + 1]
                index += 2
            else:
                images.append(args[index])
                index += 1
        submit(ws, images, tag)
        return 0
    if command == "process":
        return process(sys.argv[2], sys.argv[3])
    if command == "status":
        status(sys.argv[2])
        return 0
    if command == "read":
        read_job(sys.argv[2], sys.argv[3])
        return 0
    print(f"unknown command: {command}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
