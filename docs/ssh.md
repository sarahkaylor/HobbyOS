# OpenSSH on HobbyOS (default SSH server + client)

OpenSSH **10.6p2** (the latest portable release, 2026-11-05), built against
Debian 13's **glibc 2.41** and **OpenSSL 3.5.10 LTS**, is the default SSH
server and client on HobbyOS rootfs images.  It is staged into both the
native `make disk.img` rootfs overlay and the Debian 13 desktop rootfs
builders, shipped on the USB installer image, and registered as the
`hobbyos-openssh` apt package.

The server is **public-key authentication only**.  HobbyOS has no user
password database; the single SSH login is **`hobby`** (uid 1000) whose shell
is **Bash** (`/bin/bash`).

## Layout

| Path | Contents |
|---|---|
| `/usr/sbin/sshd` | OpenSSH 10.6p2 server (built `--without-pam`, seccomp privsep) |
| `/usr/lib/openssh/sshd-session`, `sshd-auth`, `sftp-server` | privilege-separation helpers + SFTP server (10.x split binaries) |
| `/usr/bin/ssh`, `ssh-keygen`, `ssh-copy-id`, `scp`, `sftp`, `ssh-add`, `ssh-agent`, `ssh-keyscan` | client tools |
| `/usr/share/openssh/ssh-copy-id` | upstream `ssh-copy-id` script (called by the wrapper) |
| `/etc/ssh/sshd_config`, `ssh_config`, `moduli` | HobbyOS configs (key-only server, modern algorithms) |
| `/usr/local/sbin/hobbyos-sshd-start` | boot launcher: generates host keys on first start, runs `sshd -D -e` |
| `/etc/passwd`, `/etc/group`, `/etc/shadow` | `hobby` (uid/gid 1000, `/bin/bash`) and `sshd` privsep user (uid/gid 105); no passwords (`*`) on native rootfs |
| `/etc/ssh/ssh_host_{ed25519,ecdsa,rsa}_key` | generated at first start by `hobbyos-sshd-start` (Ed25519, ECDSA P-384, RSA 4096), mode 0600 root:root |
| `/home/hobby/.ssh/authorized_keys` | user keys (mode 0600, owner 1000:1000 when created at boot) |

The tracked upstream source and prebuilt payloads live in
`third_party/openssh/` (see its `README.md` for provenance/checksums).
`tools/openssh/` holds the build recipe, update/stage scripts, configs and
launcher scripts.

## Security posture

- **Version / CVEs.**  OpenSSH 10.6p2 is the latest portable release as of
  2026-12-20.  It includes the fix for **CVE-2026-123158** (password-auth
  bypass on musl libc with PAM disabled; HobbyOS is glibc 2.41 and still
  carries the fix), the 10.6 security fixes (CVE-2026-106552, 106553, 106555,
  106582-106589, CVE-2026-55653-55655, etc.) and earlier advisories
  (CVE-2025-26465/26466, CVE-2024-6387, CVE-2023-38408, ...).  NVD and Debian tracker queries on
  2026-12-20 found **no known CVE affecting upstream portable OpenSSH
  10.6p2**; the only newer critical OpenSSH-labelled CVE (CVE-2026-125570)
  is Microsoft's Win32-OpenSSH fork, not portable OpenSSH.
- **OpenSSL.**  Linked to Debian 13's OpenSSL **3.5.10 LTS**
  (`libssl3t64 3.5.10-1~deb13u1`, supported to 2030-04-08), with
  `libcrypto.so.3`, `libz.so.1`, `libzstd.so.1`, `libcrypt.so.1` runtime
  dependencies.
- **Build hardening.**  PIE, `-fstack-protector-strong`,
  `-D_FORTIFY_SOURCE=3`, `-Wl,-z,relro,-z,now`, seccomp_filter privsep
  sandbox (`SANDBOX_SECCOMP_FILTER`), no PAM/SELinux/Kerberos/GSSAPI/utmp
  code compiled in.
- **No password login.**  `sshd_config` sets `PasswordAuthentication no`,
  `KbdInteractiveAuthentication no`, `PermitEmptyPasswords no`,
  `AuthenticationMethods publickey`, `PermitRootLogin no`, `AllowUsers hobby`,
  `StrictModes yes`, `AuthorizedKeysFile .ssh/authorized_keys`.  PAM is not
  compiled in (`--without-pam`; `UsePAM` is not a recognised directive and is
  intentionally absent).  The account is key-only even though the desktop
  Debian rootfs may carry a local desktop password hash.
- **Algorithms.**  RSA (SHA-2 signatures only: `rsa-sha2-512`/`rsa-sha2-256`;
  no legacy `ssh-rsa` SHA-1), ECC (`ssh-ed25519`, ECDSA nistp256/384/521,
  ECDH nistp256/384/521, curve25519) and post-quantum hybrids
  (`ssh-mldsa44-ed25519`, `mlkem768x25519-sha256`, `sntrup761x25519-sha512`)
  are enabled; `RequiredRSASize 3072`.  No CBC/3DES, no SHA-1 MACs, no
  compression (CVE-2026-106582 mitigation).  Forwarding/X11/agent/tunnels
  are disabled (`DisableForwarding yes`).
- **Host keys** are generated on first boot on the machine (not shipped in
  images or packages), so every install has unique keys and no private key
  material lives in the repo or apt payload.
- **SFTP** uses the built-in `internal-sftp` subsystem; `sftp-server` is
  also shipped.

## Keys and `ssh-copy-id`

- `ssh-keygen` is the standard OpenSSH 10.6p2 tool (`ssh-keygen -t ed25519`,
  `-t ecdsa -b 384`, `-t rsa -b 4096`; default RSA size 3072).
- `/usr/bin/ssh-copy-id` is a small HobbyOS wrapper around the upstream
  OpenSSH `ssh-copy-id` (`/usr/share/openssh/ssh-copy-id`).  If the user has
  no `~/.ssh/id*.pub`, it first runs
  `ssh-keygen -q -t ed25519 -N '' -C hobby@hobbyos -f ~/.ssh/id_ed25519`
  (and enforces mode 0600), then copies the public key to the remote
  computer's `~/.ssh/authorized_keys` using the normal ssh-copy-id flow.
  So a single command creates a HobbyOS key if needed and installs it on
  another computer:
  ```sh
  ssh-copy-id user@other-host
  ```
  (the client config allows password/keyboard-interactive auth for remote
  hosts so the initial copy can bootstrap; the HobbyOS *server* remains
  key-only).  Public keys can also be managed manually in
  `/home/hobby/.ssh/authorized_keys`.

## Build, staging and packaging

1. **Source & payload**: `third_party/openssh/openssh-10.6p2.tar.gz` (+
   `.asc`), `SHA256SUMS`, `hobbyos-openssh-10.6p2-{amd64,arm64}.tar.xz`.
   `tools/openssh/build-openssh-default.sh` rebuilds the payload inside a
   Debian 13 userland (glibc 2.41; `apt-get install build-essential
   libssl-dev zlib1g-dev libcrypt-dev`); `tools/openssh/update-runtime.sh`
   packs a stage tree and updates `SHA256SUMS`.
2. **Rootfs staging**:
   `tools/openssh/stage-openssh-rootfs.sh --root <ROOT_STAGE> --arch
   intel|arm` verifies the payload sha256, extracts it, installs configs,
   the sshd launcher and ssh-copy-id wrapper, ensures the `hobby` and `sshd`
   users/group/shadow entries and `/home/hobby/.ssh` exist, creates
   `/bin/bash -> ../usr/bin/bash` on merged-/usr native rootfs, and (on the
   native rootfs only, when Bash/Linux userspace is staged) appends
   `@root /bin/bash /usr/local/sbin/hobbyos-sshd-start` to `/XSTART.TXT`.
   Native disk/USB image builders (`mkdisk_ext2.py`, `mkusb.py`) root-own the
   system tree (keeping `/home/hobby`, `/tmp`, `/var/tmp` 1000:1000) and
   preserve `/etc/shadow` 0640, `/home/hobby/.ssh` 0700 and key 0600 modes.
   The `Makefile` calls it in the `disk.img` recipe right after
   `stage_apt_stack.py`/Wine staging and before package build/seeding; the
   USB image inherits the staged rootfs.  It is also called by
   `tools/chrome/mk_debian13_rootfs.sh` and
   `tools/steam/mk_steam_rootfs.sh` (which also create `sshd` uid/gid 105
   and `/run/sshd` in their chroot and start sshd from
   `/usr/local/libexec/hobbyos-session-services.sh`).
3. **Apt package**: `tools/pkg/pkgs/hobbyos-openssh.toml`
   (`version = "10.6p2-1"`, `arch = ["amd64","arm64"]`, `Priority: required`)
   ships `/usr/sbin/sshd`, `/usr/lib/openssh/*`, the client tools,
   `ssh-copy-id`, `/usr/local/sbin/hobbyos-sshd-start` and the three
   `/etc/ssh` files; added to `PKG_INSTALLED` for every rootfs and seeded
   into `/var/lib/dpkg/status`.  (`build.py` has no maintainer scripts, so
   the package is seeded-only: images built by the HobbyOS builders get
   users/configs from the stager; apt upgrades replace the binaries/configs.)
4. **Boot startup**: on the Debian 13 desktop rootfs (Chrome/Steam),
   `/usr/local/libexec/hobbyos-session-services.sh` (launched by
   `XSESSION.BIN`) starts `/usr/local/sbin/hobbyos-sshd-start` in the
   background and logs to `/var/log/hobbyos-sshd.log`.  On the native
   HobbyOS rootfs, `/XSTART.TXT` runs `@root /bin/bash /usr/local/sbin/hobbyos-sshd-start`
   (via Bash; XSTART's exec path does not honour `#!` scripts).  It can also be started manually as root:
   `/usr/local/sbin/hobbyos-sshd-start` (foreground; `sshd -D -e`).

## HobbyOS Linux-ABI fixes required by OpenSSH

Four kernel/ABI gaps were found while bringing up interactive sessions, keys and security:

- **PTY path chown/chmod** (`src/kernel/linux_compat_fd.c`,
  `src/kernel/vfs.c`): OpenSSH 10.x `pty_setowner()` calls `chown(2)` /
  `chmod(2)` on `/dev/pts/<N>` (not an fd).  Virtual PTY slaves have no
  on-disk inode, so generic VFS setattr returned `ENOENT` and every pty
  login died.  Added `l_pty_setattr_path()`/`l_pty_setattr_file()` (VFS weak
  hooks) plus a tracked mode field per pty, and extended
  `linux_compat_pty_test_suite` to assert owner/mode updates through path
  and fd stat.
- **ext2 create umask for Linux-ABI callers**
  (`src/kernel/ext2_vfs.c`): ext2 creation used a fixed 022 mask, ignoring
  `umask(2)`.  `ssh-keygen`'s `umask(077)` private-key creation therefore
  produced mode 0644 (and ssh refused the key).  ext2 create/mkdir/mknod now
  apply the process umask for Linux-ABI processes and keep the historical
  022 mask for native callers.
- **ppoll/pselect6 temporary signal mask** (`src/kernel/linux_compat_fd.c`,
  `src/kernel/linux_compat_thr.c`, `src/kernel/linux_compat_arm64.c`,
  `src/include/process.h`): OpenSSH's `server_loop2()` blocks SIGCHLD around
  `collect_children()` and passes the old (unblocked) mask to `ppoll()` so a
  child exit interrupts the wait.  HobbyOS ignored the ppoll/pselect6 mask
  argument, so SIGCHLD stayed blocked, the handler never ran, and
  `sshd-session` did not notice commands finishing (interactive/medium-length
  sessions hung intermittently).  The compat syscalls now install the
  argument mask for the wait, mark it active on the process, restore the
  pre-call mask on normal return, and restore it before the interrupting
  signal's handler frame (uc_sigmask) is built.
- **CSPRNG for `getrandom(2)` / `/dev/urandom` / SSH keys**
  (`src/kernel/net.c`): the old `net_get_random_bytes()` was a 64-bit
  xorshift mixer seeded from timer/jitter/MAC data, not a cryptographic
  generator.  It is now a ChaCha20 DRBG (RFC 8439 core) seeded and
  periodically rekeyed from hardware randomness (`RDRAND`/`RDSEED` on
  x86_64 when CPUID exposes them; `RNDR` on ARMv8.5 when present) mixed with
  boot timing/jitter/RTC/MAC/CPUID material, with a spinlock protecting
  state.  This is the source OpenSSH uses for session keys, host/user key
  generation and nonces.

## Verification

Measured on this tree (x86_64 Debian 13 rootfs image built by
`tools/chrome/mk_debian13_rootfs.sh`, booted with `obj/intel/esp_stage` in
QEMU/KVM with hostfwd `2222 -> 22`):

- **Version / algorithms in guest**:
  `ssh -V` and `sshd -V` → `OpenSSH_10.6p2, OpenSSL 3.5.10 1 Dec 2026`;
  `ssh -Q key` includes `ssh-ed25519`, `ecdsa-sha2-nistp384`, `ssh-rsa`,
  `ssh-mldsa44-ed25519`; `ssh -Q key-sig` includes `rsa-sha2-512` and
  `rsa-sha2-256`; `ssh -Q kex` includes `mlkem768x25519-sha256`,
  `sntrup761x25519-sha512`, `ecdh-sha2-nistp384`.
- **Key-only login to Bash as hobby**: Ed25519, ECDSA P-384 and RSA 4096
  user keys each log in (`uid=1000(hobby)`, `SHELL=/bin/bash`, bash 5.2.37).
  Interactive PTY login (`ssh -tt`) prints the prompt, `tty` =
  `/dev/pts/0`, `$0` = `-bash`.  `scp` upload/download round-trips;
  `sftp` works.
- **Password authentication rejected**: `ssh -o
  PubkeyAuthentication=no -o PreferredAuthentications=password,keyboard-interactive
  -o BatchMode=yes hobby@host` → `Permission denied (publickey).` (server
  offers only publickey; PAM is not compiled in).
- **Host keys**: `/etc/ssh/ssh_host_ed25519_key` (Ed25519),
  `ssh_host_ecdsa_key` (384-bit), `ssh_host_rsa_key` (4096-bit) generated
  on first boot, mode 0600 root:root.  `ssh-keyscan -t rsa,ecdsa,ed25519`
  returns all three; `ssh -o HostKeyAlgorithms=ssh-ed25519|ecdsa-sha2-nistp384|rsa-sha2-512|rsa-sha2-256`
  all succeed; legacy `ssh-rsa` (SHA-1) host key is refused.
- **`ssh-copy-id`**: from the guest, `ssh-copy-id -o
  StrictHostKeyChecking=accept-new -p 2200 remote@10.0.2.2` (against a
  temporary remote sshd on the host chroot) auto-created
  `/home/hobby/.ssh/id_ed25519` (mode 0600), installed it into the remote
  `authorized_keys`, and a subsequent key-only `ssh -p 2200 -i
  ~/.ssh/id_ed25519 remote@10.0.2.2` succeeded.
- **Automated harness**: `python3 tools/openssh/test-openssh-e2e.py
  --rootfs-image <debian13-amd64-rootfs.ext2>` boots the image with
  hostfwd and runs the key/pty/password/host-key/algorithm/config checks
  above: **27/27 checks passed** (exit 0).
- **Staging/package checks**: `bash tools/openssh/stage-openssh-rootfs.sh
  --root obj/intel/rootfs_stage --arch intel`; `python3
  tools/pkg/build.py --arch amd64 --build-dir obj/intel --out-dir
  /tmp/ssh-pkg-debs --pkg hobbyos-openssh` produces
  `hobbyos-openssh_10.6p2-1_amd64.deb` (29 archive entries, 6.8 MB
  Installed-Size); `tools/pkg/tests/run_all.sh` passes 45/45 and the x86_64
  unit-test tier passes 558/558 (`TOOLS_SKIP=1 ./run_unit_tests_intel.sh`).
- **Native HobbyOS rootfs boot**: `tools/mkdisk_ext2.py` disk assembled from
  `obj/intel/rootfs_stage` (Debian apt stack + Bash + `hobbyos-openssh`)
  booted in QEMU/KVM.  XSESSION read `XSTART.TXT` (`@root /bin/bash
  /usr/local/sbin/hobbyos-sshd-start`), sshd generated host keys and bound
  port 22; SSH key login as `hobby` (`SHELL=/bin/bash`, bash 5.2.37),
  `ssh -tt` PTY (`/dev/pts/0`, `-bash` prompt) and password rejection
  (`Permission denied (publickey).`) all succeeded.  The native rootfs gets
  `/bin/bash -> ../usr/bin/bash` (from the staged Debian bash package) so
  the login shell and XSTART launcher resolve on merged-/usr layouts.
- **Native image ownership/permissions**: `mkdisk_ext2.py` / `mkusb.py`
  normalize the ext image so all system paths (`/usr/sbin/sshd`,
  `/usr/lib/openssh/*`, `/usr/local/sbin/hobbyos-sshd-start`, `/etc/ssh`,
  `/usr/bin/bash`, libc/libcrypto, …) are root:root while `/home/hobby`,
  `/tmp`, `/var/tmp` stay 1000:1000; `/etc/shadow` is 0640 root,
  `/home/hobby/.ssh` 0700 and `authorized_keys`/host keys 0600.  Verified in
  the built ext2 image and from an SSH session: `test -w` is false for
  `/usr/sbin/sshd`, `/usr/lib/openssh/sshd-session`,
  `/usr/local/sbin/hobbyos-sshd-start`, `/etc/ssh/sshd_config`,
  `/usr/bin/bash` and `/etc/shadow`.

The same payload and configs are built for **arm64** from the same tracked
source in a Debian 13 arm64 chroot (glibc 2.41, OpenSSL 3.5.10 LTS):
`hobbyos-openssh-10.6p2-arm64.tar.xz` is packed by `update-runtime.sh ... arm64`,
`stage-openssh-rootfs.sh --arch arm` selects it, and
`mk_debian13_rootfs.sh --arch arm64` stages it identically.  Verified under
the arm64 chroot: `ssh -V` / `sshd -V` → `OpenSSH_10.6p2, OpenSSL 3.5.10 1 Dec 2026`,
`sshd -t -f /etc/ssh/sshd_config` succeeds with generated arm64 host keys, and
`python3 tools/pkg/build.py --arch arm64 --pkg hobbyos-openssh` builds
`hobbyos-openssh_10.6p2-1_arm64.deb` (17 files, 6.9 MB Installed-Size).

## Updating OpenSSH

1. Drop the new upstream tarball (+ `.asc`) into `third_party/openssh/`,
   update its checksum line in `SHA256SUMS`, and bump `VERSION` in
   `tools/openssh/build-openssh-default.sh` / `stage-openssh-rootfs.sh` and
   the apt manifest `version`.
2. Rebuild the payload in a Debian 13 chroot:
   `bash tools/openssh/build-openssh-default.sh --stage <stage>` then
   `bash tools/openssh/update-runtime.sh <stage> <version> <amd64|arm64>`.
3. Rebuild rootfs/USB images (`make ARCH=intel disk.img`, Debian rootfs
   builders) and republish the `hobbyos-openssh` `.deb` to the signed apt
   archive with the usual `tools/pkg/repo.py` + `deploy_repo.sh` flow.
4. Re-check NVD/OpenSSH advisories (no known CVE against the pinned release
   is a release requirement) and refresh the note above.

## Limitations

- No password, keyboard-interactive, PAM, Kerberos/GSSAPI, FIDO/U2F, PKCS#11
  or X11/agent/TCP forwarding support (deliberately minimal; see config).
- Host keys are per-install (generated at first boot); do not bake them into
  images.
- `hobbyos-openssh` has no postinst.  The package ships `/etc/ssh/*`
  configs, the launcher and `ssh-copy-id`, but `apt install hobbyos-openssh`
  on a foreign rootfs still needs the users/groups (`hobby`, `sshd`),
  `/run/sshd`, `/home/hobby/.ssh` and the boot hook from the HobbyOS
  builders/stager.
- The native (non-Debian) HobbyOS rootfs has no desktop-services supervisor;
  it starts sshd via `/XSTART.TXT`, which XSESSION.BIN runs at desktop boot.
  Without a graphical session, start `/usr/local/sbin/hobbyos-sshd-start`
  manually as root.
