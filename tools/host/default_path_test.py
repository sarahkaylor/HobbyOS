#!/usr/bin/env python3
"""default_path_test.py -- host test for the HobbyOS default PATH.

Checks, without a guest:
  * src/user_include/hobbyos_path.h is the canonical value and lists every
    directory a HobbyOS user needs (Linux-ABI FHS dirs, /APPS, /TOOLS, /).
  * the native shell (sh.c), the X session environment (xsession.c) and the
    libc execvpe() fallback (stdlib.c) all use that macro.
  * tools/pkg/stage_apt_stack.py writes sh/bash login + interactive-bash
    startup files carrying the same literal, and the generated snippets
    actually set PATH when executed by real /bin/sh and /bin/bash.
  * the Debian / Steam rootfs builders write the same profile.d/PATH value.

Self-registering: tools/t5/run_t5_tests.py auto-discovers
tools/*/*_test.py, so no Makefile host_tests edit is required.
"""
from __future__ import annotations

import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EXPECTED = (
    "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"
)
REQUIRED_DIRS = (
    "/usr/local/sbin",
    "/usr/local/bin",
    "/usr/sbin",
    "/usr/bin",
    "/sbin",
    "/bin",
    "/APPS",
    "/TOOLS",
    "/",
)

fails: list[str] = []
checks = 0


def check(name: str, cond: bool, detail: str = "") -> None:
    global checks
    checks += 1
    if cond:
        print(f"  PASS: {name}")
    else:
        print(f"  FAIL: {name}" + (f" -- {detail}" if detail else ""))
        fails.append(name)


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    # 1. Canonical header constant.
    header = read("src/user_include/hobbyos_path.h")
    m = re.search(
        r"#define\s+HOBBYOS_DEFAULT_PATH\s*(?:\\\s*)?\"([^\"]+)\"", header, re.S
    )
    path = m.group(1) if m else None
    check("hobbyos_path.h defines HOBBYOS_DEFAULT_PATH", m is not None)
    check("header value is the canonical default", path == EXPECTED, repr(path))
    entries = path.split(":") if path else []
    check(
        "PATH entries are absolute, unique and non-empty",
        bool(entries)
        and all(e.startswith("/") for e in entries)
        and len(entries) == len(set(entries)),
        repr(entries),
    )
    for d in REQUIRED_DIRS:
        check(f"PATH contains {d}", d in entries)

    # 2. Consumers.
    sh = read("src/user/sh.c")
    check("sh.c includes hobbyos_path.h", '#include "hobbyos_path.h"' in sh)
    check(
        "sh.c exports HOBBYOS_DEFAULT_PATH as PATH",
        'var_set("PATH", HOBBYOS_DEFAULT_PATH, 1);' in sh,
    )
    check(
        "sh.c syncs exported variables into the process environment",
        'setenv(name, val ? val : "", 1);' in sh
        and "unsetenv(name);" in sh
        and "if (v->exported) sh_env_set(nbuf, v->val);" in sh,
    )
    makefile = read("Makefile")
    sh_bin_rule = next(
        (ln for ln in makefile.splitlines() if ln.startswith("$(SH_BIN):")), ""
    )
    check(
        "Makefile links libc_stdlib.o into SH.BIN (setenv/unsetenv)",
        "$(OBJ_DIR)/libc_stdlib.o" in sh_bin_rule,
        sh_bin_rule,
    )
    check("sh.c searches /APPS and /TOOLS", '"/APPS/"' in sh and '"/TOOLS/"' in sh)
    check(
        "sh.c searches the /usr/local FHS dirs",
        '"/usr/local/bin/"' in sh and '"/usr/local/sbin/"' in sh,
    )

    xs = read("src/user/x11sess/xsession.c")
    check("xsession.c includes hobbyos_path.h", '#include "hobbyos_path.h"' in xs)
    check(
        "xsession.c seeds PATH with HOBBYOS_DEFAULT_PATH",
        '"PATH=" HOBBYOS_DEFAULT_PATH' in xs,
    )
    check('xsession.c no longer seeds bare "PATH=/"', '"PATH=/"' not in xs)

    stdlib = read("src/libc/src/stdlib.c")
    check(
        "stdlib.c includes hobbyos_path.h",
        '#include "hobbyos_path.h"' in stdlib,
    )
    check(
        "execvpe() falls back to HOBBYOS_DEFAULT_PATH",
        "path = HOBBYOS_DEFAULT_PATH;" in stdlib,
    )

    # 3. stage_apt_stack.py generated shell startup files.
    sys.path.insert(0, str(ROOT / "tools" / "pkg"))
    import stage_apt_stack as sas  # noqa: E402

    check(
        "stage_apt_stack.py HOBBYOS_DEFAULT_PATH matches header",
        sas.HOBBYOS_DEFAULT_PATH == EXPECTED,
        repr(sas.HOBBYOS_DEFAULT_PATH),
    )
    check(
        "stage_apt_stack profile.d text carries the default",
        f'export PATH="{EXPECTED}"' in sas.PROFILE_D_TEXT,
    )
    check(
        "stage_apt_stack bash.bashrc text carries the default",
        EXPECTED in sas.BASH_BASHRC_TEXT,
    )

    with tempfile.TemporaryDirectory(prefix="hb_default_path_") as td:
        root = Path(td)
        sas.write_shell_defaults(root)
        profile_d = root / "etc" / "profile.d" / "hobbyos-path.sh"
        profile = root / "etc" / "profile"
        bashrc = root / "etc" / "bash.bashrc"
        check("profile.d/hobbyos-path.sh written", profile_d.is_file())
        check("/etc/profile written", profile.is_file())
        check("/etc/bash.bashrc written", bashrc.is_file())
        check(
            "profile sources /etc/profile.d/*.sh",
            "/etc/profile.d/*.sh" in profile.read_text(encoding="utf-8"),
        )

        # Real /bin/sh sourcing the login fragment.
        r = subprocess.run(
            ["/bin/sh", "-c", f'. "{profile_d}" && printf "%s" "$PATH"'],
            env={"PATH": "/"},
            capture_output=True,
            text=True,
            check=False,
        )
        check(
            "profile.d sets the full PATH under /bin/sh from PATH=/",
            r.returncode == 0 and r.stdout == EXPECTED,
            f"rc={r.returncode} out={r.stdout!r} err={r.stderr!r}",
        )

        # Real interactive /bin/bash reading the rc file.
        def bash_path(env: dict[str, str]) -> str:
            rr = subprocess.run(
                [
                    "/bin/bash",
                    "--noprofile",
                    "--rcfile",
                    str(bashrc),
                    "-i",
                    "-c",
                    'printf "%s" "$PATH"',
                ],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            return rr.stdout if rr.returncode == 0 else f"<rc={rr.returncode}>"

        check(
            "bash.bashrc fixes legacy PATH=/",
            bash_path({"PATH": "/"}) == EXPECTED,
        )
        check(
            "bash.bashrc fixes an unset PATH (compiled-in bash default)",
            bash_path({}) == EXPECTED,
        )
        check(
            "bash.bashrc keeps an already-unified PATH",
            bash_path({"PATH": EXPECTED}) == EXPECTED,
        )

    # 4. Debian / Steam rootfs builders write the same value.
    for script in (
        "tools/chrome/mk_debian13_rootfs.sh",
        "tools/steam/mk_steam_rootfs.sh",
    ):
        text = read(script)
        check(f"{script} writes /etc/profile.d/hobbyos-path.sh",
              "/etc/profile.d/hobbyos-path.sh" in text)
        check(f"{script} carries the canonical default literal",
              EXPECTED in text)
        check(f"{script} session env PATH uses the canonical default",
              f"printf 'PATH={EXPECTED}\\n'" in text)

    print()
    if fails:
        print(f"default_path_test: FAIL ({len(fails)}/{checks} failed)")
        for f in fails:
            print(f"  - {f}")
        return 1
    print(f"default_path_test: PASS ({checks} checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
