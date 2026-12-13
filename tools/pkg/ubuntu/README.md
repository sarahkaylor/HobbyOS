# Ubuntu-sourced dependencies: the policy and its gate

HobbyOS resolves its own packages from `repo.c.sarahkaylor.com`. Upstream Ubuntu
is a **library source**, never an operating-system source. Three files and one
hook enforce that:

| File | Role |
|---|---|
| `allowlist.txt` | the only Ubuntu package names HobbyOS may install (libraries + self-contained leaf programs) |
| `blocklist.txt` | POSIX regexes for names that must never be installed (kernel, init, services, boot, display managers, X server, storage tooling, build toolchains) |
| `gen_sources.py` | writes the guest's DEB822 source, the APT pin (Ubuntu at priority 100, HobbyOS at 900), the on-guest allow files, and the apt-hook config |
| `guard_check.py` | the `DPkg::Pre-Install-Pkgs` hook: **aborts the transaction** before dpkg unpacks anything if a package is blocklisted or outside both allowlists |
| `test_policy.py` | host tests: 31 cases covering allow, deny, multi-package, fail-closed and contradiction refusal |

## Why a hook and not just pinning

APT pin priorities are a *preference*. A transitive dependency pulled in by an
otherwise-allowed package is exactly the package a human never looks at. The hook
sees every package in the transaction, including dependencies, and refuses the
whole transaction if one of them is outside policy. Pinning still matters (it
decides which archive wins a version conflict), but it is not the gate.

## Adding a package

1. Check it is a library or a self-contained program: no service unit, no udev
   rule, no kernel module, no display manager.
2. Add the name to `allowlist.txt`, run `python3 tools/pkg/ubuntu/test_policy.py`.
3. Install it in a throwaway Linux-ABI guest and record the smoke test in this
   file (package, version, command, verdict). A package whose maintainer script
   calls an unsupported syscall is a failed smoke test even if dpkg "succeeded".
4. Only then regenerate the guest policy with `gen_sources.py`.

## Escalation path (deliberate, not accidental)

An operator who needs one extra package on one guest adds it to
`/etc/hobbyos/pkg-policy/local-allow.txt` — a file the policy does not ship, so
the act is visible, local and reversible. Blocklisted names cannot be allowed
that way: `guard_check.py` checks the blocklist first and its rules are not
overridable from the guest.

## Smoke-test log

| Package | Version | Guest | Command | Verdict |
|---|---|---|---|---|
| — | — | — | *(none yet: the allowlist is a policy, not a claim of testing)* | — |
