#!/usr/bin/env python3
"""Exercise networkd recovery through its real poll loop."""

import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/test-networkd-health"


class FakeWpa:
    def __init__(self, path: Path, fail_reassociate: bool = False,
                 association_fails: bool = False, scan_results: str = "",
                 fail_command: str = "", initial_connected: bool = True):
        self.path = path
        self.fail_reassociate = fail_reassociate
        self.association_fails = association_fails
        self.scan_results = scan_results
        self.fail_command = fail_command
        self.connected = initial_connected
        self.network_id = 0
        self.next_network_id = 1
        self.network_settings = {0: {"ssid": "IntegrationNet"}}
        self.saved_profiles = {}
        self.monitor_addr = None
        self.saved_ssid = "IntegrationNet"
        self.commands = []
        self.stop_event = threading.Event()
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(str(path))
        self.sock.settimeout(0.05)
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        while not self.stop_event.is_set():
            try:
                payload, peer = self.sock.recvfrom(8192)
            except socket.timeout:
                continue
            except OSError:
                return
            command = payload.decode("utf-8", "replace").strip()
            self.commands.append(command)
            if self.fail_command and command.startswith(self.fail_command):
                response = "FAIL\n"
                try:
                    self.sock.sendto(response.encode(), peer)
                except OSError:
                    pass
                continue
            if command == "ATTACH":
                self.monitor_addr = peer
                response = "OK\n"
            elif command == "STATUS":
                state = "COMPLETED" if self.connected else "DISCONNECTED"
                ssid = self.network_settings.get(self.network_id, {}).get(
                    "ssid", self.saved_ssid)
                response = f"wpa_state={state}\nssid={ssid}\n"
                if self.connected:
                    response += f"id={self.network_id}\n"
            elif command == "SIGNAL_POLL":
                response = "RSSI=-45\n"
            elif command == "ADD_NETWORK":
                response = f"{self.next_network_id}\n"
                self.next_network_id += 1
            elif command == "LIST_NETWORKS":
                current = "\t[CURRENT]" if self.connected else ""
                response = f"network id / ssid / bssid / flags\n0\t{self.saved_ssid}\tany{current}\n"
            elif command == "DISCONNECT":
                self.connected = False
                response = "OK\n"
            elif command.startswith("SELECT_NETWORK"):
                self.network_id = int(command.split()[1])
                settings = self.network_settings.get(self.network_id, {})
                hidden_missing_directed_scan = (
                    settings.get("ssid") == "HiddenNet" and
                    settings.get("scan_ssid") != "1")
                self.connected = self.network_id == 0 or (
                    not self.association_fails and
                    not hidden_missing_directed_scan)
                response = "OK\n"
            elif command.startswith("SET_NETWORK "):
                fields = command.split(maxsplit=3)
                network_id = int(fields[1])
                settings = self.network_settings.setdefault(network_id, {})
                value = fields[3].strip('"')
                settings[fields[2]] = value
                response = "OK\n"
            elif command == "SAVE_CONFIG":
                self.saved_profiles = {
                    network_id: dict(settings)
                    for network_id, settings in self.network_settings.items()
                }
                response = "OK\n"
            elif command.startswith("REMOVE_NETWORK"):
                self.network_settings.pop(int(command.split()[1]), None)
                response = "OK\n"
            elif command == "SCAN":
                response = "OK\n"
            elif command == "SCAN_RESULTS":
                response = self.scan_results or (
                    "bssid / frequency / signal level / flags / ssid\n")
            elif command == "REASSOCIATE" and self.fail_reassociate:
                response = "FAIL\n"
            else:
                response = "OK\n"
            try:
                self.sock.sendto(response.encode(), peer)
                if command == "SCAN" and self.monitor_addr:
                    self.sock.sendto(b"CTRL-EVENT-SCAN-RESULTS\n",
                                     self.monitor_addr)
            except OSError:
                pass

    def close(self):
        self.stop_event.set()
        self.sock.close()
        self.thread.join(timeout=1)
        try:
            self.path.unlink()
        except FileNotFoundError:
            pass


def wait_for(predicate, timeout=3.0, message="condition"):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.005)
    raise AssertionError(f"timed out waiting for {message}")


def read_actions(path: Path):
    if not path.exists():
        return []
    return [line for line in path.read_text().splitlines() if line]


def queue_adapter_request(path: Path, request_id: int, command: str,
                          args=None, timeout=2):
    request = {"v": 1, "id": request_id, "cmd": command,
               "args": args if args is not None else {}}
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client.settimeout(timeout)
    client.connect(str(path))
    client.sendall((json.dumps(request) + "\n").encode())
    return client


def read_adapter_response(client, request_id: int):
    reader = client.makefile("r", encoding="utf-8")
    seen = []
    while True:
        try:
            line = reader.readline()
        except TimeoutError as error:
            raise AssertionError(
                f"adapter response timeout; received={seen!r}") from error
        response = json.loads(line)
        seen.append(response)
        if response.get("id") == request_id:
            return response


def adapter_request(path: Path, request_id: int, command: str, args=None,
                    timeout=2):
    with queue_adapter_request(path, request_id, command, args,
                               timeout=timeout) as client:
        return read_adapter_response(client, request_id)


def start_daemon(directory: Path, script: str, *, fail_reassociate=False,
                 fail_interface=None, invalid_reboot_path=False,
                 barrier_at=None, preexisting_reboot=None,
                 preexisting_guard=False, reboot_fifo=False,
                 association_fails=False, scan_results="", fail_command="",
                 initial_connected=True, dhcp_success=False, no_ip=False,
                 no_route=False, realistic_dhcp=False, dhcp_fail=False,
                 lease_router=True, fail_route_restore=False):
    wpa_path = directory / "wpa.sock"
    adapter_path = directory / "network.sock"
    action_log = directory / "actions.log"
    reboot_path = (Path("/proc/libreecho-networkd-test/reboot.request")
                   if invalid_reboot_path else directory / "reboot.request")
    guard_path = directory / "network-recovery-reboot.guard"
    if preexisting_reboot is not None:
        reboot_path.write_text(preexisting_reboot)
    if reboot_fifo:
        os.mkfifo(reboot_path)
    if preexisting_guard:
        guard_path.write_text("network-reboot-v1\n")
    wpa = FakeWpa(wpa_path, fail_reassociate=fail_reassociate,
                  association_fails=association_fails,
                  scan_results=scan_results, fail_command=fail_command,
                  initial_connected=initial_connected)
    env = os.environ.copy()
    env.update({
        "LIBREECHO_NETWORKD_TEST_FIXTURE": "1",
        "LIBREECHO_GATEWAY_PROBE_SCRIPT": script,
        "LIBREECHO_NETWORKD_TEST_ACTION_LOG": str(action_log),
    })
    if realistic_dhcp:
        # A BusyBox udhcpc run always starts with the lease script's
        # "deconfig", which flushes the address and every route; only a
        # successful lease puts the address (and, with a router option, the
        # default route) back.  Every run is counted so a test can bound the
        # number of DHCP children.
        no_ip_flag = directory / "no-ip-flag"
        no_route_flag = directory / "no-route-flag"
        if no_ip:
            no_ip_flag.write_text("1\n")
        if no_route:
            no_route_flag.write_text("1\n")
        env["LIBREECHO_NETWORKD_TEST_NO_IP"] = str(no_ip_flag)
        env["LIBREECHO_NETWORKD_TEST_NO_ROUTE"] = str(no_route_flag)
        env["LIBREECHO_NETWORKD_TEST_ROUTE_LOG"] = str(
            directory / "route-restores.log")
        if fail_route_restore:
            env["LIBREECHO_NETWORKD_TEST_FAIL_ROUTE"] = "1"
        dhcp = directory / "dhcp-oracle"
        body = "#!/bin/sh\n"
        body += f"echo run >> {directory / 'dhcp-runs.log'}\n"
        body += f": > {no_ip_flag}\n: > {no_route_flag}\n"
        if dhcp_fail:
            body += "exit 1\n"
        else:
            body += f"rm -f {no_ip_flag}\n"
            if lease_router:
                body += f"rm -f {no_route_flag}\n"
            body += "exit 0\n"
        dhcp.write_text(body)
        dhcp.chmod(0o700)
        env["LIBREECHO_NETWORKD_DHCP_ORACLE"] = str(dhcp)
    elif dhcp_success or no_ip or no_route:
        dhcp = directory / "dhcp-success"
        body = "#!/bin/sh\n"
        if no_ip:
            # The marker models an associated interface whose DHCP never ran
            # (a late association); the adopted lease clears it, mirroring a
            # real lease appearing on wlan0.
            no_ip_flag = directory / "no-ip-flag"
            no_ip_flag.write_text("1\n")
            env["LIBREECHO_NETWORKD_TEST_NO_IP"] = str(no_ip_flag)
            body += f"rm -f {no_ip_flag}\n"
        if no_route:
            # The marker models an interface that kept its address but lost
            # the default route (an interface reset does this).
            no_route_flag = directory / "no-route-flag"
            no_route_flag.write_text("1\n")
            env["LIBREECHO_NETWORKD_TEST_NO_ROUTE"] = str(no_route_flag)
            body += f"rm -f {no_route_flag}\n"
        dhcp.write_text(body + "exit 0\n")
        dhcp.chmod(0o700)
        env["LIBREECHO_NETWORKD_DHCP_ORACLE"] = str(dhcp)
    if fail_interface:
        env["LIBREECHO_NETWORKD_TEST_FAIL_INTERFACE"] = fail_interface
    if barrier_at is not None:
        env["LIBREECHO_GATEWAY_PROBE_BARRIER"] = str(
            directory / "probe-barrier")
        env["LIBREECHO_GATEWAY_PROBE_BARRIER_AT"] = str(barrier_at)
    process = subprocess.Popen(
        [str(BINARY), "--foreground", "--quiet",
         "--socket", str(adapter_path), "--wpa-ctrl", str(wpa_path),
         "--interface", "test0", "--reboot-request", str(reboot_path),
         "--reboot-guard", str(guard_path)],
        cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    wait_for(lambda: adapter_path.exists(), message="networkd socket")
    return process, wpa, adapter_path, action_log, reboot_path


def stop_daemon(process, wpa):
    process.terminate()
    try:
        process.wait(timeout=2)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=2)
    wpa.close()


def test_ordered_recovery_and_one_shot_reboot():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-order-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(16)))
        try:
            wait_for(reboot.exists, message="supervised reboot request")
            expected = ["reassociate", "interface-down", "interface-up",
                        "reboot-request"]
            assert read_actions(actions) == expected, read_actions(actions)
            assert reboot.read_text() == "reboot\n"
            assert (directory / "network-recovery-reboot.guard").read_text() == \
                "network-reboot-v1\n"
            time.sleep(0.15)
            assert read_actions(actions) == expected
            status = adapter_request(adapter, 1, "status")
            assert status["ok"] is True
            assert status["data"]["state"] == "connected"
            assert status["data"]["connectivity"] == "recovering"
            assert status["data"]["recovery_stage"] == "reboot-requested"
            assert wpa.commands.count("REASSOCIATE") == 2
        finally:
            stop_daemon(process, wpa)


def test_recovery_can_succeed_without_supervisor_request():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-recover-") as temp:
        directory = Path(temp)
        # The first post-reassociation probe window still fails (both the
        # probe and its single retry), so networkd performs its single
        # interface cycle.  The following probe succeeds.
        script = "1,0,0,0,0,0,0,0,0,1,1"
        proc, wpa, adapter, action_log, reboot = start_daemon(directory, script)
        try:
            wait_for(lambda: read_actions(action_log) ==
                     ["reassociate", "interface-down", "interface-up"],
                     message="bounded pre-reboot recovery sequence")
            wait_for(lambda: adapter_request(adapter, 9, "status")["data"]
                     ["connectivity"] == "healthy",
                     message="healthy state after interface recovery")
            time.sleep(0.15)
            assert read_actions(action_log) == [
                "reassociate", "interface-down", "interface-up"]
            assert not reboot.exists()
            assert wpa.commands.count("REASSOCIATE") == 2
        finally:
            stop_daemon(proc, wpa)


def test_explicit_commands_cancel_pending_recovery():
    for command in ("disconnect", "connect"):
        with tempfile.TemporaryDirectory(
                prefix=f"libreecho-networkd-{command}-") as temp:
            directory = Path(temp)
            barrier = directory / "probe-barrier"
            # The barrier blocks the first probe after the interface cycle;
            # the command must cancel the pending reboot escalation while that
            # probe is in flight.  Retries count as probe starts, so the plan
            # is one healthy probe, four double-miss windows and a healthy
            # probe again.
            process, wpa, adapter, actions, reboot = start_daemon(
                directory, "1," + ",".join("0" for _ in range(8)) + "," +
                ",".join("1" for _ in range(32)), barrier_at=10)
            try:
                wait_for(barrier.exists,
                         message="simultaneous client/probe barrier")
                args = None if command == "disconnect" else {
                    "ssid": "ReplacementNet", "psk": "", "security": "open"}
                client = queue_adapter_request(adapter, 2, command, args)
                try:
                    Path(f"{barrier}.release").touch()
                    response = read_adapter_response(client, 2)
                finally:
                    client.close()
                assert response["id"] == 2
                time.sleep(0.15)
                assert read_actions(actions) == [
                    "reassociate", "interface-down", "interface-up"]
                assert not reboot.exists(), (command, read_actions(actions))
            finally:
                stop_daemon(process, wpa)


def test_persistent_reboot_guard_blocks_cross_boot_loop():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-guard-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(32)),
            preexisting_guard=True)
        try:
            wait_for(lambda: read_actions(actions)[-1:] == ["reboot-request"],
                     message="guarded reboot escalation")
            time.sleep(0.1)
            assert not reboot.exists()
            status = adapter_request(adapter, 4, "status")
            assert status["data"]["recovery_stage"] == "exhausted"
        finally:
            stop_daemon(process, wpa)


def test_stale_non_reboot_request_is_not_accepted():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-stale-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(32)),
            preexisting_reboot="fastboot\n")
        try:
            wait_for(lambda: read_actions(actions)[-1:] == ["reboot-request"],
                     message="stale-request escalation")
            time.sleep(0.1)
            assert reboot.read_text() == "fastboot\n"
            status = adapter_request(adapter, 5, "status")
            assert status["data"]["recovery_stage"] == "exhausted"
        finally:
            stop_daemon(process, wpa)


def test_non_regular_reboot_request_fails_closed_without_blocking():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-fifo-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(32)),
            reboot_fifo=True)
        try:
            wait_for(lambda: read_actions(actions)[-1:] == ["reboot-request"],
                     message="FIFO-request escalation")
            status = adapter_request(adapter, 6, "status")
            assert status["data"]["recovery_stage"] == "exhausted"
            assert reboot.is_fifo()
        finally:
            stop_daemon(process, wpa)


def test_action_failures_remain_bounded():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-failure-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(32)),
            fail_reassociate=True, fail_interface="all",
            invalid_reboot_path=True)
        try:
            wait_for(lambda: read_actions(actions)[-1:] == ["reboot-request"],
                     message="failed reboot escalation")
            expected = ["reassociate", "interface-down", "interface-up",
                        "reboot-request"]
            assert read_actions(actions) == expected
            time.sleep(0.15)
            assert read_actions(actions) == expected
            assert not reboot.exists()
            status = adapter_request(adapter, 3, "status")
            assert status["data"]["recovery_stage"] == "exhausted"
        finally:
            stop_daemon(process, wpa)


def test_pending_association_keeps_daemon_responsive_and_restores_profile():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-connect-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", association_fails=True)
        try:
            client = queue_adapter_request(
                adapter, 40, "connect",
                {"ssid": "UnavailableNet", "psk": "", "security": "open"})
            try:
                started = time.monotonic()
                status = adapter_request(adapter, 41, "status")
                assert time.monotonic() - started < 0.5
                assert status["ok"] is True
                result = read_adapter_response(client, 40)
            finally:
                client.close()
            assert result["ok"] is False
            assert "association" in result["error"].lower()
            assert "REMOVE_NETWORK all" not in wpa.commands
            assert "REMOVE_NETWORK 1" in wpa.commands
            assert "SELECT_NETWORK 0" in wpa.commands
            assert wpa.network_id == 0
            assert wpa.connected is True
        finally:
            stop_daemon(process, wpa)


def test_connect_directed_scan_is_saved_for_hidden_visible_and_open_networks():
    cases = (
        ("HiddenNet", "wpa2", "hidden-pass", "WPA-PSK", False),
        ("VisibleNet", "wpa2", "visible-pass", "WPA-PSK", True),
        ("OpenNet", "open", "", "NONE", True),
    )
    for ssid, security, password, key_mgmt, initial_connected in cases:
        with tempfile.TemporaryDirectory(
                prefix="libreecho-networkd-directed-scan-") as temp:
            directory = Path(temp)
            process, wpa, adapter, actions, reboot = start_daemon(
                directory, "1,1,1", initial_connected=initial_connected,
                dhcp_success=True)
            try:
                result = adapter_request(
                    adapter, 44, "connect",
                    {"ssid": ssid, "psk": password, "security": security})
                assert result["ok"] is True, result
                assert result["data"]["state"] == "connected", result
                assert result["data"]["ssid"] == ssid, result
                assert result["data"]["ip"] == "192.0.2.10", result
                profile = wpa.saved_profiles[1]
                assert profile["ssid"] == ssid, profile
                assert profile["key_mgmt"] == key_mgmt, profile
                assert profile["scan_ssid"] == "1", profile
                if password:
                    assert profile["psk"] == password, profile
                assert wpa.commands.index("SET_NETWORK 1 scan_ssid 1") < \
                    wpa.commands.index("ENABLE_NETWORK 1") < \
                    wpa.commands.index("SELECT_NETWORK 1"), wpa.commands
                assert wpa.network_id == 1
                assert wpa.connected is True
                if initial_connected:
                    assert 0 not in wpa.saved_profiles, wpa.saved_profiles
            finally:
                stop_daemon(process, wpa)


def test_directed_scan_setting_failure_restores_previous_profile():
    with tempfile.TemporaryDirectory(
            prefix="libreecho-networkd-directed-scan-failure-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", fail_command="SET_NETWORK 1 scan_ssid")
        try:
            result = adapter_request(
                adapter, 45, "connect",
                {"ssid": "HiddenNet", "psk": "hidden-pass",
                 "security": "wpa2"})
            assert result["ok"] is False, result
            assert "scan setting rejected" in result["error"], result
            assert "REMOVE_NETWORK 1" in wpa.commands
            assert "SELECT_NETWORK 0" in wpa.commands
            assert wpa.network_id == 0
            assert wpa.connected is True
        finally:
            stop_daemon(process, wpa)


def test_preassociation_failure_restores_working_profile():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-preassoc-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", fail_command="SET_NETWORK 1 ssid")
        try:
            result = adapter_request(
                adapter, 42, "connect",
                {"ssid": "RejectedNet", "psk": "", "security": "open"})
            assert result["ok"] is False, result
            assert "SSID rejected" in result["error"]
            assert "DISABLE_NETWORK all" in wpa.commands
            assert "REMOVE_NETWORK 1" in wpa.commands
            assert "SELECT_NETWORK 0" in wpa.commands
            assert "SAVE_CONFIG" in wpa.commands
            assert wpa.network_id == 0
            assert wpa.connected is True
        finally:
            stop_daemon(process, wpa)


def test_preassociation_failure_does_not_restore_when_disconnected():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-disconnected-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", fail_command="SET_NETWORK 1 ssid",
            initial_connected=False)
        try:
            wpa.saved_ssid = "Office [CURRENT]"
            result = adapter_request(
                adapter, 43, "connect",
                {"ssid": "RejectedNet", "psk": "", "security": "open"})
            assert result["ok"] is False, result
            assert "SSID rejected" in result["error"]
            assert "REMOVE_NETWORK 1" in wpa.commands
            assert "SELECT_NETWORK 0" not in wpa.commands
            assert "SAVE_CONFIG" not in wpa.commands
            assert wpa.connected is False
        finally:
            stop_daemon(process, wpa)


def test_scan_deduplicates_ssid_and_keeps_strongest_bssid():
    rows = (
        "bssid / frequency / signal level / flags / ssid\n"
        "00:11:22:33:44:55\t2412\t-79\t[WPA2-PSK-CCMP][ESS]\tMeshNet\n"
        "00:11:22:33:44:66\t2437\t-41\t[WPA2-PSK-CCMP][ESS]\tMeshNet\n"
    )
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-scan-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", scan_results=rows)
        try:
            result = adapter_request(adapter, 50, "scan", timeout=4)
            assert result["ok"] is True, result
            networks = result["data"]["networks"]
            assert [entry["ssid"] for entry in networks] == ["MeshNet"]
            assert networks[0]["signal"] > 70, networks
        finally:
            stop_daemon(process, wpa)


def test_scan_orders_five_ghz_before_signal_sorted_24ghz():
    rows = (
        "bssid / frequency / signal level / flags / ssid\n"
        "00:11:22:33:44:70\t2412\t-20\t[WPA2-PSK-CCMP][ESS]\tStrong24\n"
        "00:11:22:33:44:71\t5785\t-70\t[WPA2-PSK-CCMP][ESS]\tPreferred5G\n"
        "00:11:22:33:44:72\t2437\t-45\t[WPA2-PSK-CCMP][ESS]\tWeak24\n"
        "00:11:22:33:44:73\t2462\t-20\t[WPA2-PSK-CCMP][ESS]\tClampStrong\n"
        "00:11:22:33:44:74\t2467\t-30\t[WPA2-PSK-CCMP][ESS]\tClampWeak\n"
    )
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-band-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", scan_results=rows)
        try:
            result = adapter_request(adapter, 51, "scan", timeout=4)
            assert result["ok"] is True, result
            networks = result["data"]["networks"]
            assert [entry["ssid"] for entry in networks] == [
                "Preferred5G", "ClampStrong", "Strong24", "ClampWeak", "Weak24"]
        finally:
            stop_daemon(process, wpa)


def test_dense_scan_truncates_without_failing():
    rows = "bssid / frequency / signal level / flags / ssid\n"
    rows += "".join(
        f"00:11:22:33:45:{i:02x}\t2412\t-{40 + i % 20}\t"
        f"[WPA2-PSK-CCMP][ESS]\tNetwork-{i:02d}-" + "x" * 180 + "\n"
        for i in range(48))
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-dense-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1", scan_results=rows)
        try:
            result = adapter_request(adapter, 52, "scan", timeout=4)
            assert result["ok"] is True, result
            assert 0 < len(result["data"]["networks"]) <= 12
        finally:
            stop_daemon(process, wpa)


def test_late_association_adopts_dhcp():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-adopt-") as temp:
        directory = Path(temp)
        # The interface is associated but has no address: the boot-time helper
        # gave up before the association completed, so nothing ran DHCP.
        # networkd must adopt the addressless interface and lease on its own.
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1,1,1,1,1,1", no_ip=True)
        try:
            wait_for(lambda: adapter_request(adapter, 1, "status")["data"]["ip"]
                     == "192.0.2.10", message="adopted DHCP lease")
            status = adapter_request(adapter, 2, "status")
            assert status["data"]["state"] == "connected", status
            assert not (directory / "no-ip-flag").exists()
            assert read_actions(actions) == [], read_actions(actions)
            assert not any(command.startswith(
                ("SELECT_NETWORK", "SET_NETWORK", "ENABLE_NETWORK",
                 "REASSOCIATE")) for command in wpa.commands)
        finally:
            stop_daemon(process, wpa)


def test_missing_default_route_is_restored():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-route-") as temp:
        directory = Path(temp)
        # The interface keeps its address but loses the default route (the
        # ladder's interface reset does this) and nothing else re-applies it.
        # networkd must put the route back from the lease it already saw,
        # without a DHCP run: udhcpc's deconfig would flush the working
        # address, and a failed lease would leave none.
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, ",".join("1" for _ in range(64)),
            realistic_dhcp=True, dhcp_fail=True)
        try:
            wait_for(lambda: adapter_request(adapter, 1, "status")["data"]
                     ["connectivity"] == "healthy", message="healthy lease")
            (directory / "no-route-flag").write_text("1\n")
            wait_for(lambda: adapter_request(adapter, 2, "status")["data"]
                     ["gateway"] == "", message="lost default route seen")
            samples = []

            def restored():
                status = adapter_request(adapter, 3, "status")["data"]
                samples.append(status)
                return status["gateway"] == "192.0.2.1"

            wait_for(restored, message="restored default route")
            assert all(sample["ip"] == "192.0.2.10" for sample in samples), \
                [sample["ip"] for sample in samples]
            assert not (directory / "no-route-flag").exists()
            assert read_actions(directory / "route-restores.log")
            assert dhcp_runs(directory) == 0, dhcp_runs(directory)
        finally:
            stop_daemon(process, wpa)


def dhcp_runs(directory: Path):
    return len(read_actions(directory / "dhcp-runs.log"))


def sample_status(adapter, seconds, request_id=100):
    samples = []
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        samples.append(adapter_request(adapter, request_id, "status")["data"])
        time.sleep(0.02)
    return samples


def test_lease_without_router_does_not_loop_dhcp():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-norouter-") as temp:
        directory = Path(temp)
        # A late association on a network whose DHCP server sends no router
        # option (an isolated IoT VLAN): adoption must lease once and treat
        # "leased, no router" as done, not re-run DHCP (each run's deconfig
        # flushes the address) in a loop.
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1,1,1,1,1,1", no_ip=True, no_route=True,
            realistic_dhcp=True, lease_router=False)
        try:
            wait_for(lambda: adapter_request(adapter, 1, "status")["data"]["ip"]
                     == "192.0.2.10", message="adopted lease without router")
            samples = sample_status(adapter, 1.5)
            runs = dhcp_runs(directory)
            assert runs <= 2, f"DHCP ran {runs} times for one routerless lease"
            assert all(sample["ip"] == "192.0.2.10" for sample in samples), \
                [sample["ip"] for sample in samples]
            assert all(sample["gateway"] == "" for sample in samples)
            assert read_actions(actions) == [], read_actions(actions)
        finally:
            stop_daemon(process, wpa)


def test_address_without_route_is_never_flushed():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-keepaddr-") as temp:
        directory = Path(temp)
        # The interface has a working address but no default route, and the
        # DHCP server does not answer.  networkd must not run DHCP for this:
        # its deconfig would flush the address and a failed lease would turn
        # "reachable on the LAN" into "no IP at all".
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,1,1,1,1,1,1,1", no_route=True,
            realistic_dhcp=True, dhcp_fail=True)
        try:
            samples = sample_status(adapter, 1.5)
            assert all(sample["ip"] == "192.0.2.10" for sample in samples), \
                [sample["ip"] for sample in samples]
            assert dhcp_runs(directory) == 0, dhcp_runs(directory)
            assert (directory / "no-route-flag").exists()
        finally:
            stop_daemon(process, wpa)


def test_route_lost_during_recovery_still_escalates():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-ladder-") as temp:
        directory = Path(temp)
        # Liveness fails after a healthy probe; once reassociation starts the
        # default route disappears, DHCP fails and the route cannot be put
        # back.  The missing route must keep feeding the ladder so it still
        # reaches the interface reset and the supervised reboot, exactly as on
        # the base branch.
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(32)),
            realistic_dhcp=True, dhcp_fail=True, fail_route_restore=True)
        try:
            wait_for(lambda: "reassociate" in read_actions(actions),
                     message="reassociation before the route is lost")
            (directory / "no-route-flag").write_text("1\n")
            # Route changes reach networkd as netlink events on a device; the
            # fixture has none, so a status request makes it re-read state.
            wait_for(lambda: adapter_request(adapter, 6, "status")["data"]
                     ["gateway"] == "", message="lost default route seen")
            wait_for(reboot.exists, timeout=5.0,
                     message="supervised reboot with the route lost")
            assert read_actions(actions) == [
                "reassociate", "interface-down", "interface-up",
                "reboot-request"], read_actions(actions)
            status = adapter_request(adapter, 7, "status")
            assert status["data"]["ip"] == "192.0.2.10", status
            assert dhcp_runs(directory) == 0, dhcp_runs(directory)
        finally:
            stop_daemon(process, wpa)


def test_single_lost_probe_reply_is_retried_before_failing():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-probe-retry-") as temp:
        directory = Path(temp)
        # Four scripted misses arrive as two retried probe windows; without
        # the single retry they would count as three consecutive liveness
        # failures and reassociate.  The action log staying empty proves the
        # retry absorbed the isolated loss.
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1,0,0,0,0," + ",".join("1" for _ in range(64)))
        try:
            wait_for(lambda: adapter_request(adapter, 3, "status")["data"]
                     ["connectivity"] == "healthy",
                     message="healthy after retried single misses")
            time.sleep(0.3)
            assert read_actions(actions) == [], read_actions(actions)
            assert not reboot.exists()
            status = adapter_request(adapter, 4, "status")
            assert status["data"]["connectivity"] == "healthy", status
        finally:
            stop_daemon(process, wpa)


def test_sustained_probe_failures_still_reassociate():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-probe-fail-") as temp:
        directory = Path(temp)
        # Retries absorb isolated loss but not sustained outages: three
        # consecutive double-miss windows still trigger reassociation.
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, "1," + ",".join("0" for _ in range(6)) + "," +
            ",".join("1" for _ in range(32)))
        try:
            wait_for(lambda: "reassociate" in read_actions(actions),
                     message="reassociation after sustained probe failures")
        finally:
            stop_daemon(process, wpa)


def main():
    test_ordered_recovery_and_one_shot_reboot()
    test_recovery_can_succeed_without_supervisor_request()
    test_explicit_commands_cancel_pending_recovery()
    test_late_association_adopts_dhcp()
    test_missing_default_route_is_restored()
    test_lease_without_router_does_not_loop_dhcp()
    test_address_without_route_is_never_flushed()
    test_route_lost_during_recovery_still_escalates()
    test_single_lost_probe_reply_is_retried_before_failing()
    test_sustained_probe_failures_still_reassociate()
    test_persistent_reboot_guard_blocks_cross_boot_loop()
    test_stale_non_reboot_request_is_not_accepted()
    test_non_regular_reboot_request_fails_closed_without_blocking()
    test_action_failures_remain_bounded()
    test_pending_association_keeps_daemon_responsive_and_restores_profile()
    test_connect_directed_scan_is_saved_for_hidden_visible_and_open_networks()
    test_directed_scan_setting_failure_restores_previous_profile()
    test_preassociation_failure_restores_working_profile()
    test_preassociation_failure_does_not_restore_when_disconnected()
    test_scan_deduplicates_ssid_and_keeps_strongest_bssid()
    test_scan_orders_five_ghz_before_signal_sorted_24ghz()
    test_dense_scan_truncates_without_failing()
    print("networkd event-loop recovery integration: ok")


if __name__ == "__main__":
    main()


def test_lost_link_after_healthy_boot_requests_reboot():
    # 2026-12-05: the Wi-Fi/BT chip hung and wlan0 vanished; with no
    # association the gateway ladder never ran and the Echo stayed offline.
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-lost-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, ",".join("1" for _ in range(64)))
        try:
            wait_for(lambda: adapter_request(adapter, 1, "status")["data"]
                     .get("connectivity") == "healthy",
                     message="healthy gateway")
            wpa.connected = False
            if wpa.monitor_addr:
                wpa.sock.sendto(
                    b"<3>CTRL-EVENT-DISCONNECTED bssid=00:00:00:00:00:00 "
                    b"reason=3 locally_generated=1\n", wpa.monitor_addr)
            wait_for(reboot.exists, message="lost-link reboot request")
            assert read_actions(actions) == ["reboot-request"], \
                read_actions(actions)
            assert reboot.read_text() == "reboot\n"
            assert (directory / "network-recovery-reboot.guard").exists()
            assert "REASSOCIATE" not in wpa.commands
        finally:
            stop_daemon(process, wpa)


def test_never_online_boot_does_not_reboot_when_link_missing():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-never-") as temp:
        directory = Path(temp)
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, ",".join("1" for _ in range(64)),
            initial_connected=False)
        try:
            time.sleep(0.8)
            assert not reboot.exists()
            assert read_actions(actions) == []
        finally:
            stop_daemon(process, wpa)


def test_sustained_health_releases_reboot_guard():
    with tempfile.TemporaryDirectory(prefix="libreecho-networkd-guard-") as temp:
        directory = Path(temp)
        guard = directory / "network-recovery-reboot.guard"
        process, wpa, adapter, actions, reboot = start_daemon(
            directory, ",".join("1" for _ in range(200)),
            preexisting_guard=True)
        try:
            assert guard.exists()
            wait_for(lambda: not guard.exists(), message="guard released")
            assert not reboot.exists()
        finally:
            stop_daemon(process, wpa)
