"""A host name set after boot must reach the shared responder.

Avahi reads the kernel host name at start-up and a SIGHUP only reloads its
static service files, so libreecho-mdnsd has to replace the responder when the
name changes. The check needs its own UTS namespace to rename the host without
touching the test runner's machine.
"""
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
HOSTNAME = 'libreecho-test1'


def run_in_uts_namespace():
    if os.environ.get('LE_MDNS_HOSTNAME_NAMESPACE') == '1':
        return
    bwrap = shutil.which('bwrap')
    if not bwrap:
        print('SKIP: bubblewrap is required to rename the host in isolation')
        raise SystemExit(0)
    command = [
        bwrap, '--unshare-user', '--unshare-uts', '--unshare-pid', '--unshare-ipc',
        '--uid', '0', '--gid', '0', '--cap-add', 'CAP_SYS_ADMIN',
        '--die-with-parent', '--ro-bind', '/', '/', '--tmpfs', '/tmp',
        '--proc', '/proc', '--dev', '/dev',
        '--setenv', 'LE_MDNS_HOSTNAME_NAMESPACE', '1',
        '--chdir', str(ROOT), sys.executable, '-B', str(Path(__file__).resolve()),
    ]
    raise SystemExit(subprocess.run(command, cwd=ROOT).returncode)


class HostnameRefresh(unittest.TestCase):
    def test_changed_hostname_replaces_the_responder(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            (root / 'etc/avahi/services').mkdir(parents=True)
            (root / 'run/dbus').mkdir(parents=True)
            dbus = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            dbus.bind(str(root / 'run/dbus/system_bus_socket'))
            dbus.listen(1)
            log = root / 'children.log'
            fake = root / 'chroot'
            fake.write_text(
                '#!/bin/sh\n'
                f'echo "$@" >> "{log}"\n'
                'trap "exit 0" TERM INT\n'
                'trap : HUP\n'
                'while :; do sleep 0.05; done\n')
            fake.chmod(0o755)
            binary = root / 'mdnsd'
            compile_result = subprocess.run([
                'cc', '-std=c99', '-Wall', '-Wextra', '-Werror',
                '-DMDNS_CHROOT="' + str(fake) + '"',
                '-DMDNS_OWNER_EXE="' + os.path.realpath(sys.executable) + '"',
                str(ROOT / 'src/adapter/mdnsd.c'),
                str(ROOT / 'src/adapter/mdns_lease.c'), '-o', str(binary)],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            path = root / 'control.sock'
            proc = subprocess.Popen(
                [str(binary), '--root', str(root), '--socket', str(path)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            try:
                deadline = time.monotonic() + 5
                while not path.exists() and time.monotonic() < deadline:
                    self.assertIsNone(proc.poll())
                    time.sleep(0.02)
                self.assertTrue(path.exists())

                def responders():
                    if not log.exists():
                        return 0
                    return sum(
                        'avahi-daemon' in line
                        for line in log.read_text().splitlines())

                deadline = time.monotonic() + 5
                while responders() < 1 and time.monotonic() < deadline:
                    self.assertIsNone(proc.poll())
                    time.sleep(0.02)
                self.assertEqual(responders(), 1, 'responder did not start')
                # An unchanged name must not churn the published record.
                time.sleep(0.5)
                self.assertEqual(responders(), 1)

                socket.sethostname(HOSTNAME)
                self.assertEqual(socket.gethostname(), HOSTNAME)
                deadline = time.monotonic() + 5
                while responders() < 2 and time.monotonic() < deadline:
                    self.assertIsNone(proc.poll())
                    time.sleep(0.02)
                self.assertEqual(responders(), 2, 'responder was not replaced')
            finally:
                dbus.close()
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.communicate(timeout=5)
                    raise
            self.assertEqual(proc.returncode, 0)
            self.assertFalse(path.exists())


if __name__ == '__main__':
    run_in_uts_namespace()
    unittest.main()
