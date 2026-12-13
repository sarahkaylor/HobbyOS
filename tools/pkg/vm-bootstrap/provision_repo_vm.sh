#!/usr/bin/env bash
# provision_repo_vm.sh — create (or converge) the HobbyOS package-repository VM
# on Proxmox c2: VM 112 `repo-hobbyos`, Debian 13 trixie genericcloud.
#
# Run ON c2 as root:
#
#     scp -i ~/.ssh/id_rsa4096_proxmox tools/pkg/vm-bootstrap/provision_repo_vm.sh \
#         root@192.168.0.19:/root/
#     ssh -i ~/.ssh/id_rsa4096_proxmox root@192.168.0.19 \
#         'bash /root/provision_repo_vm.sh --ssh-pubkey /root/repo-hobbyos_sshkeys.pub'
#
# Idempotent: re-running converges an existing VM 112 (settings, disk, cloud-init
# snippet) instead of failing, and re-downloads the cloud image only when the
# file is missing or does not match the published SHA512SUMS.
#
# Layout: 2 vCPU / 2048 MiB / 20 GiB on local-lvm, virtio-scsi-single + iothread,
# virtio net on vmbr0, serial0 socket, qemu-guest-agent, static 192.168.0.30/24.
set -euo pipefail

VMID="${VMID:-112}"
VMNAME="${VMNAME:-repo-hobbyos}"
MEMORY="${MEMORY:-2048}"
CORES="${CORES:-2}"
DISK_GB="${DISK_GB:-20}"
STORAGE="${STORAGE:-local-lvm}"
BRIDGE="${BRIDGE:-vmbr0}"
GUEST_IP="${GUEST_IP:-192.168.0.30/24}"
GUEST_GW="${GUEST_GW:-192.168.0.1}"
GUEST_DNS="${GUEST_DNS:-192.168.0.1}"
GUEST_USER="${GUEST_USER:-sarah}"
GUEST_HOST="${GUEST_HOST:-repo}"
GUEST_DOMAIN="${GUEST_DOMAIN:-c.sarahkaylor.com}"
ISO_DIR=/var/lib/vz/template/iso
IMAGE_URL=https://cloud.debian.org/images/cloud/trixie/latest
IMAGE=debian-13-genericcloud-amd64.qcow2
SNIPPET=/var/lib/vz/snippets/${VMNAME}-user.yaml
SSH_PUBKEY_FILE=""

log()  { printf '\n=== %s\n' "$*"; }
info() { printf '    %s\n' "$*"; }
die()  { printf 'FATAL: %s\n' "$*" >&2; exit 1; }

usage() {
  cat <<EOF
usage: $0 --ssh-pubkey FILE [--vmid N] [--name NAME]

  --ssh-pubkey FILE   public key to embed in cloud-init (ONLY this key is
                      authorized; no password is ever set)
  --vmid N            VM id (default $VMID)
  --name NAME         VM name (default $VMNAME)
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --ssh-pubkey) SSH_PUBKEY_FILE="${2:?}"; shift 2 ;;
    --vmid)       VMID="${2:?}"; shift 2 ;;
    --name)       VMNAME="${2:?}"; SNIPPET="/var/lib/vz/snippets/${VMNAME}-user.yaml"; shift 2 ;;
    -h|--help)    usage; exit 0 ;;
    *)            die "unknown argument: $1" ;;
  esac
done

[ "$(id -u)" -eq 0 ] || die "must run as root on the Proxmox host"
command -v qm >/dev/null || die "qm not found: this script runs on a Proxmox VE host"
[ -n "$SSH_PUBKEY_FILE" ] && [ -r "$SSH_PUBKEY_FILE" ] || die "--ssh-pubkey FILE is required"
PUBKEY="$(tr -d '\r' <"$SSH_PUBKEY_FILE" | head -n1)"
case "$PUBKEY" in
  ssh-rsa\ *|ssh-ed25519\ *|ecdsa-sha2-*) : ;;
  *) die "$SSH_PUBKEY_FILE does not look like an OpenSSH public key" ;;
esac
# The Mac client runs RequiredRSASize 4096; a 3072-bit key is silently weak here.
if [[ "$PUBKEY" == ssh-rsa\ * ]]; then
  bits="$(printf '%s\n' "$PUBKEY" | ssh-keygen -lf - | awk '{print $1}')"
  [ "${bits:-0}" -ge 4096 ] || die "RSA key is ${bits} bits; the fleet policy requires 4096"
fi

# --------------------------------------------------------------- cloud image --
fetch_image() {
  log "Debian 13 trixie genericcloud amd64 qcow2"
  mkdir -p "$ISO_DIR"
  cd "$ISO_DIR"
  local need=0
  if [ ! -s "$IMAGE" ]; then
    need=1
  else
    if [ ! -s SHA512SUMS ]; then
      curl -fsSLO "$IMAGE_URL/SHA512SUMS"
    fi
    if grep -q " $IMAGE\$" SHA512SUMS; then
      grep " $IMAGE\$" SHA512SUMS | sha512sum -c --status - && need=0 || need=1
    else
      need=1
    fi
  fi
  if [ "$need" -eq 1 ]; then
    info "downloading $IMAGE_URL/$IMAGE"
    curl -fsSL -o "$IMAGE" "$IMAGE_URL/$IMAGE"
    curl -fsSL -o SHA512SUMS "$IMAGE_URL/SHA512SUMS"
  fi
  grep " $IMAGE\$" SHA512SUMS >/dev/null || die "SHA512SUMS has no entry for $IMAGE"
  grep " $IMAGE\$" SHA512SUMS | sha512sum -c - | sed 's/^/    /'
  info "verified against the published SHA512SUMS"
}

# ---------------------------------------------------------------------- vm ----
vm_exists() { qm status "$VMID" >/dev/null 2>&1; }

create_vm() {
  log "create VM $VMID ($VMNAME)"
  qm create "$VMID" \
    --name "$VMNAME" \
    --memory "$MEMORY" --cores "$CORES" --sockets 1 --cpu host \
    --ostype l26 --scsihw virtio-scsi-single \
    --net0 "virtio,bridge=$BRIDGE" \
    --serial0 socket --vga std \
    --agent enabled=1,fstrim_cloned_disks=1 \
    --onboot 1 --tags hobbyos,pkg-repo
}

converge_settings() {
  log "converge hardware + cloud-init parameters"
  # Keep the existing NIC MAC: the generated cloud-init network-config matches on
  # MAC address, so a re-run must not hand the guest a new one.
  local mac net0
  mac="$(qm config "$VMID" | sed -n 's/^net0: virtio=\([0-9A-Fa-f:]*\),.*/\1/p')"
  if [ -n "$mac" ]; then net0="virtio=$mac,bridge=$BRIDGE"; else net0="virtio,bridge=$BRIDGE"; fi
  qm set "$VMID" \
    --name "$VMNAME" \
    --memory "$MEMORY" --cores "$CORES" --sockets 1 --cpu host \
    --scsihw virtio-scsi-single \
    --net0 "$net0" \
    --serial0 socket \
    --agent enabled=1,fstrim_cloned_disks=1 \
    --onboot 1 --tags hobbyos,pkg-repo \
    --ciuser "$GUEST_USER" \
    --ipconfig0 "ip=$GUEST_IP,gw=$GUEST_GW" \
    --nameserver "$GUEST_DNS" \
    --searchdomain "$GUEST_DOMAIN"
  # The key is embedded in the snippet's user-data (single source of truth);
  # drop any stale `sshkeys` property so it cannot authorize a key we no longer
  # ship if the custom user-data is ever removed.
  if qm config "$VMID" | grep -q '^sshkeys:'; then
    qm set "$VMID" --delete sshkeys
  fi
}

ensure_disk() {
  log "disk: $DISK_GB GiB on $STORAGE"
  if ! qm config "$VMID" | grep -q '^scsi0:'; then
    info "importing $IMAGE (this takes a minute)"
    qm importdisk "$VMID" "$ISO_DIR/$IMAGE" "$STORAGE" --format raw | tail -2 | sed 's/^/    /'
    local vol
    vol="$(qm config "$VMID" | sed -n 's/^unused0: \(.*\)$/\1/p')"
    [ -n "$vol" ] || die "importdisk produced no unused volume"
    qm set "$VMID" --scsi0 "${vol},iothread=1,discard=on,ssd=1"
  fi
  qm resize "$VMID" scsi0 "${DISK_GB}G" | sed 's/^/    /' || true
  qm set "$VMID" --boot order=scsi0
}

ensure_cloudinit() {
  log "cloud-init snippet + drive"
  mkdir -p "$(dirname "$SNIPPET")"
  cat >"$SNIPPET" <<EOF
#cloud-config
# Managed by tools/pkg/vm-bootstrap/provision_repo_vm.sh (HobbyOS package repo VM).
# PVE derives hostname/fqdn from the VM name, which must stay "repo-hobbyos",
# so the FQDN is set here instead.
hostname: $GUEST_HOST
fqdn: $GUEST_HOST.$GUEST_DOMAIN
manage_etc_hosts: true
# cloud-init's ssh module deletes and regenerates host keys by default on every
# instance-id change; keep them, the runcmd below only replaces weak ones.
ssh_deletekeys: false
user: $GUEST_USER
ssh_authorized_keys:
  - $PUBKEY
chpasswd:
  expire: false
users:
  - default
package_upgrade: true
packages:
  - qemu-guest-agent
runcmd:
  - [systemctl, enable, --now, qemu-guest-agent]
  # The admin client runs RequiredRSASize 4096 and no ssh-ed25519 in
  # PubkeyAcceptedAlgorithms, so a default 3072-bit RSA host key is rejected
  # ("Bad server host key: Invalid key length"). Enforce fleet-usable host keys
  # (RSA-4096 + ECDSA P-384) on every boot where they are weak or missing.
  - |
    set -eu
    need=0
    ssh-keygen -lf /etc/ssh/ssh_host_rsa_key.pub 2>/dev/null | grep -q '^4096 ' || need=1
    ssh-keygen -lf /etc/ssh/ssh_host_ecdsa_key.pub 2>/dev/null | grep -q '^384 ' || need=1
    if [ "\$need" = 1 ]; then
      rm -f /etc/ssh/ssh_host_rsa_key /etc/ssh/ssh_host_rsa_key.pub \\
            /etc/ssh/ssh_host_ecdsa_key /etc/ssh/ssh_host_ecdsa_key.pub
      ssh-keygen -q -t rsa -b 4096 -N '' -C '$GUEST_HOST.$GUEST_DOMAIN rsa4096' -f /etc/ssh/ssh_host_rsa_key
      ssh-keygen -q -t ecdsa -b 384 -N '' -C '$GUEST_HOST.$GUEST_DOMAIN ecdsa384' -f /etc/ssh/ssh_host_ecdsa_key
      chmod 600 /etc/ssh/ssh_host_rsa_key /etc/ssh/ssh_host_ecdsa_key
      systemctl restart ssh
    fi
EOF
  chmod 0644 "$SNIPPET"
  if ! qm config "$VMID" | grep -q '^ide2:.*cloudinit'; then
    qm set "$VMID" --ide2 "${STORAGE}:cloudinit"
  fi
  qm set "$VMID" --cicustom "user=local:snippets/$(basename "$SNIPPET")"
  qm cloudinit update "$VMID" >/dev/null
  info "snippet: $SNIPPET"
}

start_vm() {
  log "start + wait for sshd"
  if [ "$(qm status "$VMID" | awk '{print $2}')" != "running" ]; then
    qm start "$VMID"
  fi
  local i
  for i in $(seq 1 60); do
    if timeout 2 bash -c "</dev/tcp/${GUEST_IP%%/*}/22" 2>/dev/null; then
      info "sshd reachable on ${GUEST_IP%%/*}:22 after ~$((i * 3))s"
      return 0
    fi
    sleep 3
  done
  die "guest sshd did not come up on ${GUEST_IP%%/*}:22 (check: qm terminal $VMID)"
}

show() {
  log "VM $VMID configuration"
  qm config "$VMID" | sed 's/^/    /'
  log "next: harden the guest, then deploy the archive"
  cat <<EOF
    scp -i ~/.ssh/id_rsa4096_hobbyrepo tools/pkg/vm-bootstrap/harden_repo_vm.sh $GUEST_USER@${GUEST_IP%%/*}:/tmp/
    ssh -i ~/.ssh/id_rsa4096_hobbyrepo $GUEST_USER@${GUEST_IP%%/*} 'sudo bash /tmp/harden_repo_vm.sh'
EOF
}

main() {
  fetch_image
  vm_exists || create_vm
  converge_settings
  ensure_disk
  ensure_cloudinit
  start_vm
  show
}

main "$@"
