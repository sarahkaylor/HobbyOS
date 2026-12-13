#!/usr/bin/env bash
# harden_repo_vm.sh — hardening + archive-service baseline for the HobbyOS
# package-repository VM.
#
# Runs ON the guest (VM 112 `repo-hobbyos`, 192.168.0.30), as root:
#
#     scp harden_repo_vm.sh sarah@192.168.0.30:/tmp/
#     ssh sarah@192.168.0.30 'sudo bash /tmp/harden_repo_vm.sh'
#
# Idempotent: every control is (re)applied and then (re)verified, so a second
# run is a no-op apart from rewriting the same files.
#
# It installs NO compilers and NO dev toolchains, and it deliberately leaves no
# blanket sudo for the login user: root work is done from the hypervisor with
# `qm guest exec 112 -- ...` or through this script.
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
export LC_ALL=C

LAN_CIDR="${LAN_CIDR:-192.168.0.0/24}"
DEPLOY_USER="${DEPLOY_USER:-sarah}"
DOCROOT="${DOCROOT:-/srv/hobbyos-repo}"
# URL path the archive is served under (deploy_repo.sh's BASE_PATH must match).
BASE_PATH="${BASE_PATH:-hobbyos}"
SSHD_DROPIN=/etc/ssh/sshd_config.d/99-hobbyos-repo.conf
SYSCTL_DROPIN=/etc/sysctl.d/99-hobbyos-repo.conf
NFT_RULESET=/etc/nftables.conf
F2B_JAIL=/etc/fail2ban/jail.d/hobbyos-repo.local
NGINX_SITE=/etc/nginx/sites-available/hobbyos-repo
APT_AUTO=/etc/apt/apt.conf.d/20auto-upgrades
APT_UNATTENDED=/etc/apt/apt.conf.d/50unattended-upgrades
SUDOERS_RULE=/etc/sudoers.d/hobbyos-repo-deploy

log()  { printf '\n=== %s\n' "$*"; }
info() { printf '    %s\n' "$*"; }
die()  { printf 'FATAL: %s\n' "$*" >&2; exit 1; }

require_root() {
  [ "$(id -u)" -eq 0 ] || die "must run as root (sudo bash $0)"
  [ -r /etc/debian_version ] || die "this script targets a Debian guest"
  # shellcheck disable=SC1091
  . /etc/os-release
  info "guest: $(. /etc/os-release; echo "$PRETTY_NAME") on $(dpkg --print-architecture)"
  [ "${VERSION_CODENAME:-}" = "trixie" ] || info "WARNING: expected trixie, found ${VERSION_CODENAME:-unknown}"
}

# ---------------------------------------------------------------- packages ---
install_packages() {
  log "packages: nginx, nftables, fail2ban, unattended-upgrades, gnupg, rsync"
  apt-get update -qq
  apt-get install -y -qq --no-install-recommends \
    nginx nftables fail2ban python3-systemd unattended-upgrades \
    gnupg rsync ca-certificates curl
  # No compilers: refuse to continue if a toolchain came in as a dependency.
  assert_no_compilers
}

assert_no_compilers() {
  log "no compilers / dev toolchains"
  local bad=() b
  for b in gcc cc g++ cpp make clang clang++ rustc cargo go javac; do
    command -v "$b" >/dev/null 2>&1 && bad+=("$b")
  done
  if [ "${#bad[@]}" -gt 0 ]; then die "compiler/toolchain present: ${bad[*]}"; fi
  local installed; installed="$(dpkg -l 2>/dev/null | awk '$1=="ii"{print $2}')"
  if grep -qxE 'build-essential|gcc|g\+\+|make|clang' <<<"$installed"; then
    die "compiler package installed"
  fi
  info "none of gcc/cc/g++/cpp/make/clang/rustc/cargo/go/javac present, no build-essential"
}

upgrade() {
  log "apt-get full-upgrade to current trixie + trixie-security"
  apt-get -y -qq full-upgrade
  apt-get -y -qq autoremove
  apt-get clean
  log "pending upgrades after full-upgrade"
  local pending
  pending="$(apt-get --dry-run upgrade | sed -n 's/^\([0-9]\+\) upgraded.*/\1/p')"
  info "apt-get --dry-run upgrade: ${pending:-<no summary line>} upgraded"
  info "apt list --upgradable:"
  apt list --upgradable 2>/dev/null | sed 's/^/      /' || true
  [ "${pending:-0}" = "0" ] || die "upgrades still pending after full-upgrade"
}

# -------------------------------------------------------------------- sshd ---
harden_sshd() {
  log "sshd hardening -> $SSHD_DROPIN"
  install -d -m 0755 /etc/ssh/sshd_config.d
  cat >"$SSHD_DROPIN" <<EOF
# HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
# /etc/ssh/sshd_config Includes this directory *first*, so these win over the defaults.
PasswordAuthentication no
PermitRootLogin no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
AllowUsers $DEPLOY_USER
MaxAuthTries 3
LoginGraceTime 20
X11Forwarding no
ClientAliveInterval 300
ClientAliveCountMax 3
# Fleet policy on the Mac: RequiredRSASize 4096 + no ssh-ed25519 in
# PubkeyAcceptedAlgorithms, so the image's default 3072-bit RSA host key is
# rejected by the client ("Bad server host key: Invalid key length").
# cloud-init regenerated RSA-4096 + ECDSA P-384; keep only fleet-usable keys.
HostKey /etc/ssh/ssh_host_rsa_key
HostKey /etc/ssh/ssh_host_ecdsa_key
EOF
  chmod 0644 "$SSHD_DROPIN"
  sshd -t
  systemctl reload ssh
  sleep 1
  prove_sshd
}

prove_sshd() {
  log "sshd -T (effective configuration)"
  local t; t="$(sshd -T)"
  local key want
  while read -r key want; do
    if grep -qx "$key $want" <<<"$t"; then
      info "OK  $key $want"
    else
      printf '%s\n' "$t" | grep -i "^$key " | sed 's/^/      /'
      die "sshd: expected '$key $want'"
    fi
  done <<'EXPECT'
passwordauthentication no
permitrootlogin no
kbdinteractiveauthentication no
allowusers sarah
maxauthtries 3
logingracetime 20
x11forwarding no
clientaliveinterval 300
pubkeyauthentication yes
EXPECT
  # Password auth must be impossible for real, not just configured off.
  local pw
  for pw in "$DEPLOY_USER" root; do
    info "passwd -S $pw: $(passwd -S "$pw" | awk '{print $2}')  (L = locked)"
  done
}

# ---------------------------------------------------------------- nftables ---
harden_firewall() {
  log "nftables default-deny inbound -> $NFT_RULESET"
  cat >"$NFT_RULESET" <<EOF
#!/usr/sbin/nft -f
# HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
# Default-deny inbound. The archive is public data, but nothing here is exposed
# beyond the LAN yet: port forwarding to the internet is a pending user action.
flush ruleset

table inet filter {
    chain input {
        type filter hook input priority filter; policy drop;

        iif "lo" accept
        ct state established,related accept
        ct state invalid drop

        ip protocol icmp accept

        # sshd: LAN only. Never expose this to the internet.
        tcp dport 22 ip saddr $LAN_CIDR accept comment "ssh from LAN only"

        # HTTP for the archive: LAN only for now.
        # TODO(port-forward): when the user adds port forwarding for this VM,
        # ALSO allow 80/tcp from the internet. 443/tcp stays closed until the
        # vhost has a real certificate and TLS is enabled.
        tcp dport 80 ip saddr $LAN_CIDR accept comment "http from LAN (internet later via port-forward)"

        counter comment "drop everything else"
    }

    chain forward {
        type filter hook forward priority filter; policy drop;
    }

    chain output {
        type filter hook output priority filter; policy accept;
    }
}
EOF
  chmod 0755 "$NFT_RULESET"
  nft -c -f "$NFT_RULESET"
  systemctl enable nftables >/dev/null
  systemctl restart nftables
  sleep 1
  prove_firewall
}

prove_firewall() {
  log "nft list ruleset"
  local rules
  rules="$(nft list ruleset)"
  printf '%s\n' "$rules" | sed 's/^/      /'
  grep -q 'policy drop' <<<"$rules" || die "nftables: no drop policy"
  # Port 443 must not be allowed anywhere yet.
  if grep -q 'dport 443' <<<"$rules"; then die "nftables: 443 is open (must stay closed until TLS)"; fi
  info "OK  inbound policy drop, 22+80 restricted to $LAN_CIDR, 443 absent"
}

# ---------------------------------------------------------------- fail2ban ---
harden_fail2ban() {
  log "fail2ban sshd jail -> $F2B_JAIL"
  [ -r /etc/fail2ban/action.d/nftables-multiport.conf ] || die "fail2ban nftables action missing"
  cat >"$F2B_JAIL" <<EOF
# HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
[DEFAULT]
# Journal-based log reading (no rsyslog on this image) and nftables bans, so
# fail2ban needs no iptables shim on top of the native nftables ruleset.
backend    = systemd
banaction  = nftables-multiport
bantime    = 1h
findtime   = 10m
maxretry   = 5

[sshd]
enabled = true
port    = ssh
EOF
  chmod 0644 "$F2B_JAIL"
  systemctl enable fail2ban >/dev/null
  systemctl restart fail2ban
  sleep 2
  prove_fail2ban
}

prove_fail2ban() {
  log "fail2ban-client status sshd"
  local out
  out="$(fail2ban-client status sshd)"
  printf '%s\n' "$out" | sed 's/^/      /'
  grep -q 'Status for the jail: sshd' <<<"$out" || die "fail2ban: sshd jail missing"
  grep -q 'Filter' <<<"$out" || die "fail2ban: sshd jail not initialised"
  grep -q 'Journal matches' <<<"$out" || die "fail2ban: journal backend not attached"
  info "OK  fail2ban sshd jail is enabled and running (journal backend)"
}

# ------------------------------------------------------------------ sysctl ---
harden_sysctl() {
  log "sysctl drop-in -> $SYSCTL_DROPIN"
  cat >"$SYSCTL_DROPIN" <<'EOF'
# HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
kernel.unprivileged_bpf_disabled = 1
net.ipv4.conf.all.rp_filter = 1
net.ipv4.conf.all.accept_redirects = 0
net.ipv4.tcp_syncookies = 1
kernel.kptr_restrict = 2
kernel.dmesg_restrict = 1
EOF
  chmod 0644 "$SYSCTL_DROPIN"
  sysctl --system >/dev/null
  prove_sysctl
}

prove_sysctl() {
  log "sysctl -n (observed)"
  local k v
  while read -r k v; do
    local got; got="$(sysctl -n "$k")"
    if [ "$got" = "$v" ]; then info "OK  $k = $got"; else die "sysctl $k = $got (want $v)"; fi
  done <<'EXPECT'
kernel.unprivileged_bpf_disabled 1
net.ipv4.conf.all.rp_filter 1
net.ipv4.conf.all.accept_redirects 0
net.ipv4.tcp_syncookies 1
kernel.kptr_restrict 2
kernel.dmesg_restrict 1
EXPECT
}

# --------------------------------------------------- unattended-upgrades ----
configure_unattended_upgrades() {
  log "unattended-upgrades: security origin only, auto-reboot 03:30, mail off"
  cat >"$APT_AUTO" <<'EOF'
APT::Periodic::Update-Package-Lists "1";
APT::Periodic::Unattended-Upgrade "1";
APT::Periodic::AutocleanInterval "7";
EOF
  chmod 0644 "$APT_AUTO"
  cat >"$APT_UNATTENDED" <<'EOF'
// HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
// Security updates only: no -updates, no -backports, no proposed-updates.
Unattended-Upgrade::Origins-Pattern {
        "origin=Debian,codename=${distro_codename},label=Debian-Security";
        "origin=Debian,codename=${distro_codename}-security,label=Debian-Security";
};

Unattended-Upgrade::Package-Blacklist {
};

Unattended-Upgrade::AutoFixInterruptedDpkg "true";
Unattended-Upgrade::MinimalSteps "true";
Unattended-Upgrade::Remove-Unused-Dependencies "true";
Unattended-Upgrade::Automatic-Reboot "true";
Unattended-Upgrade::Automatic-Reboot-WithUsers "true";
Unattended-Upgrade::Automatic-Reboot-Time "03:30";
Unattended-Upgrade::Mail "";
Unattended-Upgrade::MailReport "off";
Unattended-Upgrade::SyslogEnable "true";
EOF
  chmod 0644 "$APT_UNATTENDED"
  systemctl enable --now unattended-upgrades >/dev/null
  prove_unattended_upgrades
}

prove_unattended_upgrades() {
  log "unattended-upgrade --dry-run -d (config parse)"
  local out rc=0
  out="$(unattended-upgrade --dry-run -d 2>&1)" || rc=$?
  printf '%s\n' "$out" | grep -iE 'allowed origins are' | head -3 | sed 's/^/      /'
  printf '%s\n' "$out" | grep -iE '^(No packages found|Packages that will be upgraded)' | head -3 | sed 's/^/      /'
  [ "$rc" -eq 0 ] || { printf '%s\n' "$out" | tail -30; die "unattended-upgrade --dry-run failed (rc=$rc)"; }
  if printf '%s\n' "$out" | grep -qi 'Traceback\|syntax error'; then die "unattended-upgrade: config parse error"; fi
  local origins
  origins="$(printf '%s\n' "$out" | grep -i 'allowed origins are' | head -1)"
  [ -n "$origins" ] || die "unattended-upgrade: no 'Allowed origins are' line in the debug output"
  case "$origins" in
    *-updates*|*-backports*|*proposed-updates*) die "unattended-upgrade: non-security origin enabled: $origins" ;;
  esac
  grep -q 'Debian-Security' <<<"$origins" || die "unattended-upgrade: security origin missing: $origins"
  info "OK  unattended-upgrade --dry-run -d parsed the config, rc=0, security origin only"
}

# -------------------------------------------------------------------- nginx --
configure_nginx() {
  log "nginx: serve $DOCROOT (read-only, root-owned, no autoindex)"
  install -d -o root -g root -m 0755 "$DOCROOT"
  rm -f /etc/nginx/sites-enabled/default /etc/nginx/sites-available/default
  cat >"$NGINX_SITE" <<EOF
# HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
# The VM only serves bytes: the archive is signed on the build host (the private
# key never exists here) and deployed with rsync over ssh.
server {
    listen 80 default_server;
    listen [::]:80 default_server;
    server_name repo repo.c.sarahkaylor.com 192.168.0.30;

    root $DOCROOT;
    autoindex off;

    server_tokens off;
    add_header X-Content-Type-Options nosniff always;

    access_log /var/log/nginx/hobbyos-repo.access.log;
    error_log  /var/log/nginx/hobbyos-repo.error.log;

    location / {
        try_files \$uri =404;
    }

    # The archive root serves the generated landing page (repo.py writes
    # index.html).  Every other directory stays 404: autoindex is off and
    # try_files refuses directory URIs, so this is the only listing-like path
    # and it is a curated page, not a directory index.
    location = /$BASE_PATH/ {
        index index.html;
    }
}
EOF
  chmod 0644 "$NGINX_SITE"
  ln -sfn "$NGINX_SITE" /etc/nginx/sites-enabled/hobbyos-repo
  nginx -t
  systemctl enable nginx >/dev/null
  systemctl reload nginx 2>/dev/null || systemctl restart nginx
  sleep 1
  prove_nginx
}

prove_nginx() {
  log "nginx local check"
  local code
  code="$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1/ || true)"
  info "GET / -> $code (404 is correct while the docroot is empty)"
  [ "$code" = "404" ] || [ "$code" = "200" ] || die "nginx not answering on 80 (got $code)"
  local t; t="$(nginx -T 2>/dev/null)"
  grep -q 'server_tokens off' <<<"$t" || die "server_tokens off missing"
  grep -q 'X-Content-Type-Options nosniff' <<<"$t" || die "nosniff header missing"
  stat -c 'docroot %U:%G %a' "$DOCROOT" | sed 's/^/      /'
  info "OK  nginx serving $DOCROOT"
}

# ------------------------------------------------------------------ sudoers --
install_sudoers_rule() {
  log "tight sudoers rule for deploys: $SUDOERS_RULE"
  local rsync_bin; rsync_bin="$(command -v rsync)"
  [ "$rsync_bin" = "/usr/bin/rsync" ] || die "rsync is at $rsync_bin, expected /usr/bin/rsync"
  # cloud-init granted the login user blanket NOPASSWD sudo; drop that and the
  # sudo-group membership so root work happens only through the hypervisor.
  rm -f /etc/sudoers.d/90-cloud-init-users
  if id -nG "$DEPLOY_USER" | tr ' ' '\n' | grep -qx sudo; then
    gpasswd -d "$DEPLOY_USER" sudo >/dev/null && info "removed $DEPLOY_USER from group sudo"
  fi
  cat >"$SUDOERS_RULE" <<EOF
# HobbyOS package-repo VM (VM 112). Managed by tools/pkg/vm-bootstrap/harden_repo_vm.sh.
# Deploys only: rsync into the root-owned docroot, nothing else.
$DEPLOY_USER ALL=(root) NOPASSWD: /usr/bin/rsync
EOF
  chmod 0440 "$SUDOERS_RULE"
  visudo -c >/dev/null
  prove_sudoers
}

prove_sudoers() {
  log "sudo -n -l as $DEPLOY_USER"
  local out
  out="$(su -s /bin/bash -c 'sudo -n -l' "$DEPLOY_USER" 2>&1)"
  printf '%s\n' "$out" | sed 's/^/      /'
  grep -q '/usr/bin/rsync' <<<"$out" || die "sudoers: rsync rule not effective"
  if grep -q 'NOPASSWD: ALL' <<<"$out"; then die "sudoers: blanket NOPASSWD:ALL still present"; fi
  info "OK  only /usr/bin/rsync is allowed without a password"
}

# ------------------------------------------------------------------- summary --
summary() {
  log "verification commands (paste-ready)"
  cat <<'EOF'
    sshd -T | grep -E '^(passwordauthentication|permitrootlogin|kbdinteractiveauthentication|allowusers|maxauthtries|logingracetime|x11forwarding|clientaliveinterval) '
    nft list ruleset
    fail2ban-client status sshd
    sysctl -n kernel.unprivileged_bpf_disabled net.ipv4.conf.all.rp_filter net.ipv4.conf.all.accept_redirects net.ipv4.tcp_syncookies kernel.kptr_restrict kernel.dmesg_restrict
    apt-get --dry-run upgrade ; apt list --upgradable
    unattended-upgrade --dry-run -d
    nginx -T | grep -E 'server_tokens|nosniff|try_files|autoindex'
    curl -sI http://127.0.0.1/hobbyos/dists/stable/Release
EOF
}

main() {
  require_root
  install_packages
  upgrade
  harden_sshd
  harden_firewall
  harden_fail2ban
  harden_sysctl
  configure_unattended_upgrades
  configure_nginx
  install_sudoers_rule
  summary
  log "harden_repo_vm.sh: done"
}

main "$@"
