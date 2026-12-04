#!/usr/bin/env python3
"""Apply the Platform's OTA v3 health adapter to a dev build tree, in place.

The signed release build compiles a snapshot of LibreEcho-UI that the Platform
adapter (tools/mt8163-arm32/ui/ota_v3_health.py) has rewritten: src/api.c,
web/js/app.js and every init/*.init. A dev build must ship the same rewrites or
the pushed web daemon, overview page and init scripts would differ from what
the image runs.

The release path copies the whole tree, which would touch every file and force
a full rebuild. Here each adapted file is written only when its content
changes, so make stays incremental.

usage: apply_platform_adapter.py ADAPTER_DIR SOURCE_DIR BUILD_TREE
"""
import importlib.util
import sys
from pathlib import Path


def write_if_changed(path, text):
    path = Path(path)
    if path.exists() and path.read_text() == text:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return True


def main():
    adapter_dir, source, tree = (Path(arg) for arg in sys.argv[1:4])
    spec = importlib.util.spec_from_file_location(
        "ota_v3_health", adapter_dir / "ota_v3_health.py")
    adapter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(adapter)

    changed = []
    api = adapter.adapt_api((source / "src/api.c").read_text())
    if write_if_changed(tree / "src/api.c", api):
        changed.append("src/api.c")
    js = adapter.adapt_js((source / "web/js/app.js").read_text())
    if write_if_changed(tree / "web/js/app.js", js):
        changed.append("web/js/app.js")
    header = (adapter_dir / "ota_v3_health.h").read_text()
    if write_if_changed(tree / "src/ota_v3_health.h", header):
        changed.append("src/ota_v3_health.h")
    wanted = set()
    for script in sorted((source / "init").glob("*.init")):
        wanted.add(script.name)
        text = adapter.adapt_init(script.name, script.read_text())
        target = tree / "init" / script.name
        if write_if_changed(target, text):
            changed.append("init/" + script.name)
        target.chmod(0o755)
    for stale in (tree / "init").glob("*.init"):
        if stale.name not in wanted:
            stale.unlink()
    adapter.verify_init(tree / "init")
    if changed:
        print("platform adapter: updated " + ", ".join(changed))


if __name__ == "__main__":
    main()
