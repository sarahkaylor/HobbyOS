#!/usr/bin/env python3
"""End-to-end OpenSSH test for a HobbyOS Debian 13 x86_64 rootfs image.

Builds a throwaway disk with tools/chrome/mk_chrome_disk.py from a rootfs built
by tools/chrome/mk_debian13_rootfs.sh (which already ships sshd + Bash + user
hobby + the session-services boot hook), injects three test public keys, boots
it under QEMU/KVM, and checks:

  * sshd starts automatically from the desktop session services supervisor
  * public-key login as hobby (uid 1000, shell /bin/bash) with Ed25519,
    ECDSA P-384 and RSA 4096 user keys
  * interactive PTY login (ssh -tt) works
  * password / keyboard-interactive authentication is rejected
  * host keys are RSA 4096 + ECDSA P-384 + Ed25519, mode 0600 root
  * modern RSA/ECC/PQ host key and KEX algorithms are available and legacy
    ssh-rsa SHA-1 host keys are refused
  * sshd -T effective config is key-only (no PAM/password/root login)
  * scp and sftp work; ssh-keygen creates mode-0600 private keys

Usage:
  python3 tools/openssh/test-openssh-e2e.py \\
      --rootfs-image /var/tmp/ssh-d13d/debian13-amd64-rootfs.ext2

Exit code 0 means every check passed.
"""
import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
OVMF = Path("/usr/share/OVMF/OVMF_CODE_4M.fd")


def run(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


class E2E:
    def __init__(self, args):
        self.args = args
        self.tmp = Path(tempfile.mkdtemp(prefix="hobbyos-ssh-e2e-"))
        self.qemu = None
        self.port = args.port
        self.known_hosts = self.tmp / "known_hosts"
        self.serial = self.tmp / "serial.log"
        self.keydir = self.tmp / "keys"
        self.checks: list[tuple[str, bool, str]] = []
        self.keys = {}

    def check(self, name, cond, detail=""):
        self.checks.append((name, bool(cond), detail))
        mark = "PASS" if cond else "FAIL"
        print(f"[{mark}] {name}" + (f" -- {detail}" if detail and not cond else ""))
        return bool(cond)

    # ---- setup ----
    def build_keys(self):
        self.keydir.mkdir(mode=0o700)
        for name, typ, bits in (("ed25519", "ed25519", None),
                                ("ecdsa", "ecdsa", 384),
                                ("rsa", "rsa", 4096)):
            path = self.keydir / f"id_{name}"
            cmd = ["ssh-keygen", "-q", "-t", typ, "-N", "", "-f", str(path)]
            if bits:
                cmd[4:4] = ["-b", str(bits)]
            r = run(cmd)
            if r.returncode != 0:
                raise RuntimeError(f"ssh-keygen {name} failed: {r.stderr}")
            self.keys[name] = path
        auth = self.tmp / "authorized_keys"
        auth.write_text("".join((self.keydir / f"id_{n}.pub").read_text()
                                for n in ("ed25519", "ecdsa", "rsa")))
        auth.chmod(0o600)
        return auth

    def build_disk(self):
        auth = self.build_keys()
        disk = self.tmp / "disk.img"
        esp = self.args.esp_dir
        root_stage = self.args.rootfs_stage
        cmd = [
            sys.executable, str(REPO / "tools/chrome/mk_chrome_disk.py"),
            "--out", str(disk),
            "--debian-ext2", str(self.args.rootfs_image),
            "--esp-dir", str(esp),
            "--hobbyos-root-dir", str(root_stage),
            "--inject", f"{auth}:home/hobby/.ssh/authorized_keys:0600",
        ]
        r = run(cmd, timeout=600)
        if r.returncode != 0:
            raise RuntimeError(f"mk_chrome_disk.py failed:\n{r.stdout}\n{r.stderr}")
        # The injected authorized_keys is root-owned, mode 0600; OpenSSH's
        # StrictModes accepts root ownership for user key files.
        return disk

    def boot(self, disk):
        if not OVMF.is_file():
            raise RuntimeError(f"OVMF firmware not found: {OVMF}")
        ovmf = self.tmp / "ovmf.fd"
        shutil.copyfile(OVMF, ovmf)
        cmd = [
            "qemu-system-x86_64", "-M", "q35", "-smp", "8", "-m", "8192M",
            "-drive", f"if=pflash,format=raw,file={ovmf}",
            "-display", "none", "-serial", f"file:{self.serial}",
            "-device", "pcie-root-port,id=pcie.1,bus=pcie.0,slot=1",
            "-drive", f"file={disk},format=raw,id=disk0,if=none",
            "-device", "nvme,drive=disk0,serial=1234,bus=pcie.1",
            "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{self.port}-:22",
            "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56",
            "-device", "virtio-gpu-pci", "-vga", "none",
            "-action", "shutdown=poweroff",
        ]
        if Path("/dev/kvm").exists() and not self.args.tcg:
            cmd[1:1] = ["-enable-kvm", "-cpu", "host"]
        else:
            cmd[1:1] = ["-cpu", "max"]
        self.qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.PIPE, text=True)

    def ssh_cmd(self, key="ed25519", extra=None, target="hobby@127.0.0.1"):
        cmd = [
            "ssh", "-p", str(self.port), "-i", str(self.keys[key]),
            "-o", f"UserKnownHostsFile={self.known_hosts}",
            "-o", "StrictHostKeyChecking=no",
            "-o", "ConnectTimeout=5", "-o", "BatchMode=yes",
        ] + (extra or []) + [target]
        return cmd

    def ssh(self, command, key="ed25519", extra=None, timeout=20, input_text=None):
        return run(self.ssh_cmd(key, extra) + [command], timeout=timeout,
                   input=input_text)

    def wait_ready(self):
        deadline = time.time() + self.args.timeout
        last = ""
        while time.time() < deadline:
            if self.qemu is not None and self.qemu.poll() is not None:
                raise RuntimeError("QEMU exited early:\n" + self.serial_tail())
            r = self.ssh("echo SSH_READY", timeout=8)
            if r.returncode == 0 and "SSH_READY" in r.stdout:
                return True
            last = (r.stderr or r.stdout).strip()
            time.sleep(1.5)
        raise RuntimeError(f"sshd did not become ready within {self.args.timeout}s; "
                           f"last: {last}\n{self.serial_tail()}")

    def serial_tail(self, n=30):
        if not self.serial.exists():
            return "(no serial log)"
        lines = self.serial.read_text(errors="replace").splitlines()
        return "\n".join(lines[-n:])

    # ---- assertions ----
    def test_identity_shell(self):
        r = self.ssh("echo READY; id -u; id -un; echo SHELL=$SHELL; "
                     "echo BASH=$BASH_VERSION; echo HOME=$HOME")
        out = r.stdout
        self.check("key login as hobby over sshd (auto-started)", r.returncode == 0 and "READY" in out, out + r.stderr)
        self.check("hobby uid=1000", out.splitlines()[1:2] == ["1000"] if len(out.splitlines()) > 1 else False, out)
        self.check("login shell is Bash", "SHELL=/bin/bash" in out and "BASH=5." in out, out)

    def test_versions_algorithms(self):
        r = self.ssh("ssh -V 2>&1; sshd -V 2>&1; echo KEYS; ssh -Q key; "
                     "echo SIGS; ssh -Q key-sig; echo KEX; ssh -Q kex")
        out = r.stdout
        self.check("OpenSSH 10.6p2 + OpenSSL 3.5.10 LTS",
                   "OpenSSH_10.6p2" in out and "OpenSSL 3.5.10" in out,
                   out.splitlines()[:2])
        want_keys = ["ssh-ed25519", "ecdsa-sha2-nistp384",
                     "ecdsa-sha2-nistp521", "ssh-rsa", "ssh-mldsa44-ed25519"]
        missing = [k for k in want_keys if k not in out.splitlines()]
        self.check("RSA + ECC (incl. PQ signature) key algorithms present",
                   not missing, f"missing {missing}")
        want_sigs = ["rsa-sha2-512", "rsa-sha2-256"]
        missing = [k for k in want_sigs if k not in out.splitlines()]
        self.check("RSA SHA-2 signature algorithms present", not missing,
                   f"missing {missing}")
        want_kex = ["mlkem768x25519-sha256", "sntrup761x25519-sha512",
                    "curve25519-sha256", "ecdh-sha2-nistp384"]
        missing = [k for k in want_kex if k not in out.splitlines()]
        self.check("PQ + ECC KEX algorithms present", not missing, f"missing {missing}")

    def test_effective_config(self):
        r = self.ssh("sudo /usr/sbin/sshd -T -f /etc/ssh/sshd_config")
        cfg = {}
        for line in r.stdout.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2:
                cfg[parts[0].lower()] = parts[1]
        self.check("sshd -T succeeds", r.returncode == 0 and bool(cfg), r.stderr[-200:])
        expect = {
            "passwordauthentication": "no",
            "kbdinteractiveauthentication": "no",
            "pubkeyauthentication": "yes",
            "authenticationmethods": "publickey",
            "permitemptypasswords": "no",
            "permitrootlogin": "no",
            "allowusers": "hobby",
            "strictmodes": "yes",
            "authorizedkeysfile": ".ssh/authorized_keys",
            "x11forwarding": "no",
            "allowtcpforwarding": "no",
            "allowagentforwarding": "no",
            "disableforwarding": "yes",
            "compression": "no",
            "requiredrsasize": "3072",
            "port": "22",
        }
        bad = {k: (cfg.get(k), v) for k, v in expect.items() if cfg.get(k) != v}
        self.check("sshd config is key-only/minimal (verified via sshd -T)",
                   not bad, f"mismatches: {bad}")
        self.check("sshd was built --without-pam (no usepam directive)",
                   "usepam" not in cfg, "usepam unexpectedly present")

    def test_user_key_types(self):
        for name in ("ed25519", "ecdsa", "rsa"):
            r = self.ssh(f"echo KEYTYPE_{name}", key=name)
            self.check(f"public-key auth with {name} user key",
                       r.returncode == 0 and f"KEYTYPE_{name}" in r.stdout,
                       r.stderr.strip())

    def test_host_keys(self):
        r = self.ssh("sudo sh -c 'for f in /etc/ssh/ssh_host_ed25519_key "
                     "/etc/ssh/ssh_host_ecdsa_key /etc/ssh/ssh_host_rsa_key; "
                     "do stat -c \"%a %U %n\" $f; done; "
                     "ssh-keygen -lf /etc/ssh/ssh_host_rsa_key.pub; "
                     "ssh-keygen -lf /etc/ssh/ssh_host_ecdsa_key.pub'")
        out = r.stdout
        self.check("host keys are root-owned mode 0600",
                   all(line.startswith("600 root ") for line in out.splitlines()[:3])
                   and len(out.splitlines()) >= 3, out)
        rsa_line = next((l for l in out.splitlines() if l.endswith("(RSA)")), "")
        ecdsa_line = next((l for l in out.splitlines() if l.endswith("(ECDSA)")), "")
        self.check("RSA host key is 4096 bits and ECDSA is 384 bits",
                   rsa_line.startswith("4096 ") and ecdsa_line.startswith("384 "),
                   out)

        ks = run(["ssh-keyscan", "-T", "5", "-p", str(self.port),
                  "-t", "ssh-ed25519,rsa,ecdsa-sha2-nistp384", "127.0.0.1"],
                 timeout=15)
        kout = ks.stdout
        self.check("ssh-keyscan returns Ed25519 + ECDSA P-384 + RSA host keys",
                   "ssh-ed25519" in kout and "ecdsa-sha2-nistp384" in kout
                   and "ssh-rsa" in kout, ks.stderr + kout)

        for alg in ("ssh-ed25519", "ecdsa-sha2-nistp384", "rsa-sha2-512",
                    "rsa-sha2-256"):
            r = self.ssh(f"echo HOSTALG_{alg}",
                         extra=["-o", f"HostKeyAlgorithms={alg}"])
            self.check(f"host key algorithm negotiates: {alg}",
                       r.returncode == 0 and f"HOSTALG_{alg}" in r.stdout,
                       r.stderr.strip())
        # No SHA-1 ssh-rsa host key offered by the server.
        r = self.ssh("true", extra=[
            "-o", "HostKeyAlgorithms=ssh-rsa",
            "-o", "PubkeyAcceptedAlgorithms=+ssh-rsa",
        ])
        self.check("legacy ssh-rsa (SHA-1) host key is refused",
                   r.returncode != 0,
                   "unexpectedly connected: " + r.stdout)

    def test_password_rejected(self):
        r = self.ssh("true", extra=[
            "-o", "PubkeyAuthentication=no",
            "-o", "PreferredAuthentications=password,keyboard-interactive",
            "-o", "NumberOfPasswordPrompts=1",
            "-o", "BatchMode=yes",
        ])
        merged = (r.stdout + r.stderr)
        self.check("password/keyboard-interactive auth rejected",
                   r.returncode != 0 and "Permission denied (publickey" in merged,
                   merged.strip()[-200:])

    def test_pty(self):
        cmd = self.ssh_cmd() + ["-tt"]
        r = run(cmd, input="echo PTY_OK; tty; echo ZERO=$0; echo SHELL=$SHELL; exit\n",
                timeout=25)
        out = r.stdout.replace("\r", "")
        self.check("interactive PTY login works (ssh -tt)",
                   "PTY_OK" in out and "/dev/pts/" in out and "ZERO=-bash" in out
                   and "SHELL=/bin/bash" in out,
                   f"rc={r.returncode} out={out[-300:]!r} err={r.stderr[-200:]!r}")

    def test_scp_sftp(self):
        src = self.tmp / "upload.txt"
        src.write_text("hobbyos-ssh-scp-payload\n")
        r = run([
            "scp", "-P", str(self.port), "-i", str(self.keys["ed25519"]),
            "-o", f"UserKnownHostsFile={self.known_hosts}",
            "-o", "StrictHostKeyChecking=no", "-o", "BatchMode=yes",
            str(src), "hobby@127.0.0.1:/home/hobby/e2e-upload.txt",
        ], timeout=25)
        back = self.ssh("cat /home/hobby/e2e-upload.txt; rm -f /home/hobby/e2e-upload.txt")
        self.check("scp upload (SFTP backend) round-trips",
                   r.returncode == 0 and "hobbyos-ssh-scp-payload" in back.stdout,
                   r.stderr + back.stderr)
        batch = f"get /etc/hostname {self.tmp / 'hostname.dl'}\n"
        r = run([
            "sftp", "-P", str(self.port), "-i", str(self.keys["ed25519"]),
            "-o", f"UserKnownHostsFile={self.known_hosts}",
            "-o", "StrictHostKeyChecking=no", "-o", "BatchMode=yes",
            "-b", "-", "hobby@127.0.0.1",
        ], input=batch, timeout=25)
        self.check("sftp (internal-sftp) subsystem works",
                   r.returncode == 0 and (self.tmp / "hostname.dl").is_file(),
                   r.stderr[-200:])

    def test_keygen_mode(self):
        r = self.ssh("rm -f /home/hobby/e2e_k /home/hobby/e2e_k.pub; "
                     "timeout 10 ssh-keygen -q -t ed25519 -N \"\" -f /home/hobby/e2e_k; "
                     "stat -c %a /home/hobby/e2e_k; "
                     "rm -f /home/hobby/e2e_k /home/hobby/e2e_k.pub", timeout=40)
        self.check("ssh-keygen private key is mode 0600 (ext2 umask ABI fix)",
                   r.stdout.strip() == "600", f"rc={r.returncode} {r.stdout!r} {r.stderr!r}")

    def test_guest_log_clean(self):
        r = self.ssh("sudo tail -n 50 /var/log/hobbyos-sshd.log 2>/dev/null")
        text = r.stdout
        bad = [tok for tok in ("KERNEL PANIC", "memory fault", "fatal:",
                               "No hostkeys available", "sshd -t failed")
               if tok.lower() in text.lower()]
        serial = self.serial.read_text(errors="replace") if self.serial.exists() else ""
        serial_bad = [tok for tok in ("KERNEL PANIC", "memory fault") if tok in serial]
        self.check("no kernel faults / sshd startup errors",
                   not bad and not serial_bad, f"log={bad} serial={serial_bad}")

    # ---- lifecycle ----
    def run_all(self):
        print(f"workspace: {self.tmp}")
        disk = self.build_disk()
        self.boot(disk)
        try:
            self.wait_ready()
            for fn in (self.test_identity_shell, self.test_versions_algorithms,
                       self.test_effective_config, self.test_user_key_types,
                       self.test_host_keys, self.test_password_rejected,
                       self.test_pty, self.test_scp_sftp, self.test_keygen_mode,
                       self.test_guest_log_clean):
                try:
                    fn()
                except Exception as exc:  # noqa: BLE001
                    self.check(fn.__name__ + " (exception)", False, repr(exc))
        finally:
            self.shutdown()
        failed = [c for c in self.checks if not c[1]]
        print(f"\n{len(self.checks) - len(failed)}/{len(self.checks)} checks passed")
        if failed:
            print("FAILED:")
            for name, _, detail in failed:
                print(f"  - {name}: {detail}")
            print("serial tail:\n" + self.serial_tail())
            return 1
        if self.args.keep:
            print(f"kept workspace: {self.tmp}")
        else:
            shutil.rmtree(self.tmp, ignore_errors=True)
        return 0

    def shutdown(self):
        if self.qemu and self.qemu.poll() is None:
            try:
                self.ssh("sudo poweroff", timeout=5)
            except Exception:
                pass
            for _ in range(15):
                if self.qemu.poll() is not None:
                    break
                time.sleep(0.5)
            if self.qemu.poll() is None:
                self.qemu.kill()
                self.qemu.wait(timeout=5)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rootfs-image", required=True,
                    help="Debian 13 ext2 image from mk_debian13_rootfs.sh")
    ap.add_argument("--esp-dir", default=str(REPO / "obj/intel/esp_stage"))
    ap.add_argument("--rootfs-stage", default=str(REPO / "obj/intel/rootfs_stage"))
    ap.add_argument("--port", type=int, default=22222)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--tcg", action="store_true", help="disable KVM (slow)")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    args.rootfs_image = Path(args.rootfs_image)
    if not args.rootfs_image.is_file():
        sys.exit(f"rootfs image not found: {args.rootfs_image}")
    return E2E(args).run_all()


if __name__ == "__main__":
    sys.exit(main())
