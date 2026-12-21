# HobbyOS OpenSSH 10.6p2 payload

This directory contains the pinned upstream OpenSSH source and the prebuilt
HobbyOS runtime payload used by the default SSH server + client.

- **Upstream source:** `openssh-10.6p2.tar.gz` (portable OpenSSH 10.6p2,
  released 2026-11-05) from
  <https://cdn.openbsd.org/pub/OpenBSD/OpenSSH/portable/>.
- **Source checksum:** `9ae44872090cf2f06b3cf9ff147e7f16f309671340763ed2f99248398ae29d5b`
  (matches the base64 SHA256 in the official release notes:
  `muRIcgkM8vBrPPn/FH5/FvMJZxNAdj7S+ZJIOYrinVs=`).
- **Signature:** `openssh-10.6p2.tar.gz.asc` (GPG, Damien Miller
  `7168 B983 815A 5EEF 59A4  ADFD 2A3F 414E 7360 60BA`; the release key is at
  <https://cdn.openbsd.org/pub/OpenBSD/OpenSSH/RELEASE_KEY.asc>).
- **Prebuilt payloads:**
  - `hobbyos-openssh-10.6p2-amd64.tar.xz`
  - `hobbyos-openssh-10.6p2-arm64.tar.xz`
  Each archive extracts rootfs-relative `usr/` + `etc/ssh/moduli`:
  `usr/sbin/sshd`, `usr/lib/openssh/{sshd-session,sshd-auth,sftp-server}`,
  `usr/bin/{ssh,ssh-keygen,scp,sftp,ssh-add,ssh-agent,ssh-keyscan}` and
  `usr/share/openssh/ssh-copy-id`.

## Provenance / build recipe

Built from the tracked source tarball **inside Debian 13 (trixie)** so the
binaries require glibc 2.41 and link OpenSSL 3.5.10 LTS (`libcrypto.so.3`),
`libz.so.1` and `libzstd.so.1` — the same runtime libraries every HobbyOS
Debian 13 rootfs ships. Do not build on a newer host distro (e.g. Ubuntu 26.04
with glibc 2.43): the resulting binaries will not start in the HobbyOS rootfs.

The reproducible recipe is `tools/openssh/build-openssh-default.sh` (run inside
a Debian 13 userland with `build-essential libssl-dev zlib1g-dev libcrypt-dev`).
It configures OpenSSH 10.6p2 with:

```
--prefix=/usr --sysconfdir=/etc/ssh --libexecdir=/usr/lib/openssh
--with-privsep-user=sshd --with-privsep-path=/run/sshd --with-pid-dir=/run
--without-pam --without-selinux --without-kerberos5
--disable-utmp --disable-wtmp --disable-lastlog --disable-utmpx --disable-wtmpx
--disable-pututline --disable-pututxline --disable-security-key
--with-default-path=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/
--with-cflags="-O2 -g -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE"
--with-ldflags="-Wl,-z,relro -Wl,-z,now -pie"
```

and packs the result with `tools/openssh/update-runtime.sh <stage> 10.6p2
<amd64|arm64>`.

## Configuration, user and startup scripts

Tracked in the repo (installed by `tools/openssh/stage-openssh-rootfs.sh`):

- `tools/openssh/conf/sshd_config` — key-only HobbyOS policy (`hobby` only,
  modern RSA/ECC/PQ algorithms, no password/PAM/root login).
- `tools/openssh/conf/ssh_config` — client policy.
- `tools/openssh/bin/hobbyos-sshd-start` — first-start host-key generator
  (RSA 4096, ECDSA P-384, Ed25519) + foreground sshd launcher.
- `tools/openssh/bin/ssh-copy-id` — wrapper that creates an Ed25519 key when
  the user has none, then runs the upstream `ssh-copy-id`.

## Security / CVE status (research date 2026-12-20)

- OpenSSH 10.6p2 is the latest portable release and fixes CVE-2026-123158
  (password-auth bypass on musl libc with PAM disabled), the 10.6 fixes
  (CVE-2026-106552, -106553, -106555, -106582 through -106589,
  CVE-2026-55653 through -55655) and all earlier upstream advisories
  (CVE-2026-35385 through -35388, -35414, -59995 through -60002,
  -73281 through -73283, CVE-2025-26465/26466, CVE-2024-6387, ...).
- No known CVE affects upstream portable OpenSSH 10.6p2 as of 2026-12-20
  (NVD/Debian tracker queries recorded in `docs/ssh.md`).
- OpenSSL 3.5.10 LTS (Debian trixie 3.5.10-1~deb13u1, supported to 2030-04-08)
  is linked dynamically.

## License

OpenSSH is BSD-style (ISC/BSD 2/3-clause); see the source tarball's `LICENCE`.
OpenSSL is Apache-2.0. OpenSSH's `ssh-copy-id` script retains its BSD license
header. No OpenSSL code is bundled in the payload (dynamic link only).

Verify: `cd third_party/openssh && sha256sum -c SHA256SUMS`.
