# Ubuntu-sourced dependencies: what HobbyOS may take, and what stops the rest

Status: **policy implemented, upstream mirroring not enabled** (2026-12-12).
Companion: `tools/pkg/ubuntu/README.md` (operator how-to), `docs/pkg-repo-plan.md` §5.

HobbyOS runs two kinds of program (see the plan §2.1). Linux-ABI programs need
libraries — `libc6`, `libstdc++6`, `zlib1g`, `libx11-6`, `libfreetype6` and so on —
and re-packaging all of them for a hobby OS is wasted effort when Ubuntu already
builds them. The goal is therefore narrow and explicit: **pull libraries and
self-contained leaf programs from Ubuntu, never the operating system.**

## The rule

| Category | Ubuntu | Why |
|---|---|---|
| shared libraries (`lib*`) | **allowed** via allowlist | pure userspace code, no services |
| self-contained leaf programs (`jq`, `less`, `file`) | **allowed** via allowlist | no init integration, no daemons |
| kernel, bootloader, firmware, initramfs | **never** | HobbyOS's kernel is not a `.deb`; these would install dead weight that assumes Linux |
| init/service management (`systemd`, `dbus`, `udev`, `polkit`, `snapd`) | **never** | the guest has no PID-1 service model for them; maintainer scripts would half-run |
| display managers and X servers (`gdm3`, `lightdm`, `xserver-xorg-core`) | **never** | HobbyOS ships its own X server and desktop |
| storage/partitioning tooling (`e2fsprogs`, `parted`, `util-linux`) | **never** | can reformat the very volumes HobbyOS boots from |
| build toolchains (`gcc`, `binutils`, `make`, `dpkg-dev`) | **never** | turns the guest into a build host; huge dependency closure |

The machine-readable form is `tools/pkg/ubuntu/blocklist.txt` (regexes) and
`allowlist.txt` (explicit names). `gen_sources.py` refuses to generate a policy in
which a name is both allowed and blocked.

## Two layers, because one is not enough

1. **APT pinning** (`50hobbyos-ubuntu-pin`): the HobbyOS origin is priority 900,
   `archive.ubuntu.com` / `security.ubuntu.com` are 100. APT semantics for
   `100 <= P < 500` are "install only if no other distribution provides the
   package", so a HobbyOS package always shadows an Ubuntu one.
2. **Install gate** (`guard_check.py`, `DPkg::Pre-Install-Pkgs` hook): panics the
   transaction *before* dpkg unpacks anything if a package matches the blocklist
   or is outside both allowlists. This is the layer that matters, because pinning
   is a preference and a transitive dependency is exactly the package no human
   reviews. The hook fails closed: an empty or missing policy is exit 2, not exit 0.

Proof that the gate works is a host test, not a promise:
`python3 tools/pkg/ubuntu/test_policy.py` → `PASS 31/31`, covering kernel/init/
display-manager/bootloader/storage blocks, unknown-package refusal, multi-package
transactions, and the fail-closed path.

## Adding a library (procedure)

1. Name goes into `allowlist.txt`; run `test_policy.py`.
2. Install it in a throwaway Debian-13 Linux-ABI guest; record package, version,
   command and verdict in `tools/pkg/ubuntu/README.md`'s smoke-test log.
3. If its maintainer scripts call an unsupported syscall, the smoke test fails and
   the package does **not** enter the allowlist — that is the whole point of the
   log: this file must never claim a package is "probably fine".

## What is not implemented here

* **Mirroring**: no Ubuntu suite is fetched or re-signed by the HobbyOS archive
  yet (`repo.py --ubuntu-mirror` is the planned hook). Until then the guest's
  Ubuntu source, if enabled by an operator, points at Ubuntu directly.
* **Version ceiling**: the allowlist does not pin versions. A stable suite plus
  the smoke-test log is the control; if Ubuntu ships a library that needs a newer
  glibc than the guest's pin, `ld.so` fails loudly at exec and the smoke test
  catches it before a user does.
