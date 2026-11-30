#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# check-host-escape.sh BUILD_DIR [ROOTFS]
#
# Self-checking (NO-GOLDEN) verification gate for native host shell/exec escape:
#   1. Default (HostShell=false): guest /bin/bash and /bin/sh stay in AArch64 RootFS.
#   2. HostShell=true (via POWERARM_HOSTSHELL=1 and JSON Config): guest /bin/bash,
#      /usr/bin/bash, and /bin/sh -c "..." escape directly to native host ppc64le
#      while scrubbing POWERARM_PORTABLE and guest MangoHud/RootFS LD_PRELOAD.
#   3. Guest-only absolute script path (/bin/sh /guest-only.sh) stays in RootFS
#      even when HostShell=true.
#   4. Explicit powerarm-host-exec and powerarm-host-shell escape cleanly even
#      when HostShell=false, scrubbing guest PATH/LD_LIBRARY_PATH/SHELL.
#   5. POWERarmBash stays inside AArch64 RootFS even when POWERARM_HOSTSHELL=1
#      is set in the caller's environment.

set -u

build=${1:?usage: check-host-escape.sh BUILD_DIR [ROOTFS]}
rootfs=${2:-${XDG_DATA_HOME:-$HOME/.local/share}/powerarm/RootFS/ArchLinuxARM-m2}

build=$(cd "$build" && pwd)
emu="$build/Bin/POWERarm"
host_exec="$build/Bin/powerarm-host-exec"
host_shell="$build/Bin/powerarm-host-shell"
pbash="$build/Bin/POWERarmBash"

for req in "$emu" "$host_exec" "$host_shell" "$pbash"; do
  [ -x "$req" ] || { echo "check-host-escape: missing executable $req" >&2; exit 2; }
done
[ -d "$rootfs/usr/include" ] || { echo "check-host-escape: no headers in $rootfs" >&2; exit 2; }

host_arch=$(uname -m)
w=$(mktemp -d "${TMPDIR:-/tmp}/check-host-escape.XXXXXX") || exit 2
trap 'rm -rf "$w"' EXIT INT TERM
mkdir -p "$w/bin" "$w/home" "$w/run" "$w/cache" "$w/overlay"
printf '{"Config":{}}\n' > "$w/empty-cfg.json"
printf '{"Config":{"HostShell":"1"}}\n' > "$w/hostshell-cfg.json"

# Guest-only script placed in a private RootFSOverlay so it exists in the guest
# at /usr/local/bin/guest_only_probe.sh and does NOT exist on the host!
mkdir -p "$w/overlay/usr/local/bin"
cat > "$w/overlay/usr/local/bin/guest_only_probe.sh" <<'EOF'
#!/bin/sh
uname -m
EOF
chmod +x "$w/overlay/usr/local/bin/guest_only_probe.sh"

cat > "$w/agent_probe.c" <<'EOF'
// NO-GOLDEN: simulates an emulated AArch64 agent harness spawning shells/tools
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int run_child(const char* file, char* const argv[], int use_path) {
  pid_t pid = fork();
  if (pid < 0) return 2;
  if (pid == 0) {
    if (use_path) execvp(file, argv);
    else execv(file, argv);
    perror("exec");
    _exit(127);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  const char* mode = argv[1];
  if (strcmp(mode, "bash-path-preload") == 0) {
    setenv("LD_PRELOAD", "/usr/lib/mangohud/libMangoHud_shim.so", 1);
    char* a[] = {"bash", "-c", argv[2], NULL};
    return run_child("bash", a, 1);
  }
  if (strcmp(mode, "bash-path") == 0) {
    char* a[] = {"bash", "-c", argv[2], NULL};
    return run_child("bash", a, 1);
  }
  if (strcmp(mode, "sh-abs") == 0) {
    char* a[] = {"/bin/sh", "-c", argv[2], NULL};
    return run_child("/bin/sh", a, 0);
  }
  if (strcmp(mode, "sh-script") == 0) {
    char* a[] = {"/bin/sh", argv[2], NULL};
    return run_child("/bin/sh", a, 0);
  }
  if (strcmp(mode, "direct") == 0) {
    return run_child(argv[2], &argv[2], 0);
  }
  return 2;
}
EOF
clang --target=aarch64-linux-gnu --sysroot="$rootfs" -fuse-ld=lld -O2 \
  "$w/agent_probe.c" -o "$w/bin/agent_probe" || exit 2

pass=0
fail=0
ok() { pass=$((pass + 1)); echo "ok   $*"; }
bad() { fail=$((fail + 1)); echo "FAIL $*"; }

run_guest() {
  local cfg=$1
  shift
  local envs=()
  while [ $# -gt 0 ] && [[ "$1" == *=* ]]; do
    envs+=("$1")
    shift
  done
  local out rc attempt
  for attempt in 1 2 3; do
    out=$(env -i PATH=/usr/bin:/bin HOME="$w/home" TMPDIR="$w/run" LC_ALL=C \
      POWERARM_APP_CONFIG="$cfg" \
      POWERARM_SERVERSOCKETPATH="check-host-escape.$$.Socket" \
      POWERARM_PORTABLE=1 \
      POWERARM_ROOTFS="$rootfs" \
      POWERARM_ROOTFSOVERLAY="$w/overlay" \
      POWERARM_APP_CACHE_LOCATION="$w/cache/" \
      "${envs[@]}" "$emu" "$@" 2>&1)
    rc=$?
    case $out in *"connect to POWERarmServer"*) sleep 1; continue ;; esac
    break
  done
  printf '%s' "$out"
  return $rc
}

# Warm up private server
run_guest "$w/empty-cfg.json" /usr/bin/uname -m >/dev/null 2>&1 || true

# 1. Default (HostShell=false): bash and /bin/sh stay in AArch64 guest
out1=$(run_guest "$w/empty-cfg.json" "$w/bin/agent_probe" bash-path "uname -m")
if [ "$out1" = "aarch64" ]; then
  ok "default (HostShell=0): guest execvp('bash', '-c', 'uname -m') stays in aarch64"
else
  bad "default (HostShell=0): expected 'aarch64', got '$out1'"
fi

# 2. POWERARM_HOSTSHELL=1: bash-path and sh-abs escape to native host!
out2=$(run_guest "$w/empty-cfg.json" POWERARM_HOSTSHELL=1 \
  "$w/bin/agent_probe" bash-path-preload 'printf "%s|%s|%s" "$(uname -m)" "${POWERARM_PORTABLE:-unset}" "${LD_PRELOAD:-unset}"')
if [ "$out2" = "${host_arch}|unset|unset" ]; then
  ok "POWERARM_HOSTSHELL=1: execvp('bash', ...) escaped to native $host_arch and scrubbed PORTABLE/MangoHud"
else
  bad "POWERARM_HOSTSHELL=1 bash-path: got '$out2', expected '${host_arch}|unset|unset'"
fi

out3=$(run_guest "$w/hostshell-cfg.json" "$w/bin/agent_probe" sh-abs "uname -m")
if [ "$out3" = "$host_arch" ]; then
  ok "Config.json HostShell=1: /bin/sh -c 'uname -m' escaped to native $host_arch"
else
  bad "Config.json HostShell=1: expected '$host_arch', got '$out3'"
fi

# 3. Guest-only script path (/bin/sh /usr/local/bin/guest_only_probe.sh) stays in RootFS!
out4=$(run_guest "$w/hostshell-cfg.json" "$w/bin/agent_probe" sh-script "/usr/local/bin/guest_only_probe.sh")
if [ "$out4" = "aarch64" ]; then
  ok "HostShell=1 safety: guest-only absolute script (/usr/local/bin/guest_only_probe.sh) stayed in aarch64"
else
  bad "HostShell=1 safety: expected 'aarch64' for guest-only script, got '$out4'"
fi

# 4. Explicit powerarm-host-exec & powerarm-host-shell (with HostShell=0!)
out5=$(run_guest "$w/empty-cfg.json" \
  PATH="$rootfs/usr/bin:/usr/bin:/bin" \
  LD_LIBRARY_PATH="$rootfs/usr/lib:/tmp/keep-lib" \
  "$w/bin/agent_probe" direct "$host_exec" /bin/sh -c 'printf "%s|%s|%s" "$(uname -m)" "$LD_LIBRARY_PATH" "$PATH"')
if [ "$out5" = "${host_arch}|/tmp/keep-lib|/usr/bin:/bin" ]; then
  ok "powerarm-host-exec: escaped to $host_arch and scrubbed guest RootFS entries from PATH & LD_LIBRARY_PATH"
else
  bad "powerarm-host-exec: got '$out5', expected '${host_arch}|/tmp/keep-lib|/usr/bin:/bin'"
fi

out6=$(run_guest "$w/empty-cfg.json" SHELL="$host_shell" \
  "$w/bin/agent_probe" direct "$host_shell" -c 'printf "%s|%s" "$(uname -m)" "$SHELL"')
case "$out6" in
"${host_arch}|/"*sh)
  if [[ "$out6" != *"powerarm-host-shell"* ]]; then
    ok "powerarm-host-shell: acted as drop-in \$SHELL and restored real host SHELL ($out6)"
  else
    bad "powerarm-host-shell did not restore real SHELL ($out6)"
  fi
  ;;
*)
  bad "powerarm-host-shell failed: got '$out6'"
  ;;
esac

# 5. POWERarmBash stays in aarch64 even when caller sets POWERARM_HOSTSHELL=1!
out7=$(env -i PATH=/usr/bin:/bin HOME="$w/home" TMPDIR="$w/run" LC_ALL=C \
  POWERARM_APP_CONFIG="$w/empty-cfg.json" \
  POWERARM_SERVERSOCKETPATH="check-host-escape.$$.Socket" \
  POWERARM_PORTABLE=1 \
  POWERARM_ROOTFS="$rootfs" \
  POWERARM_APP_CACHE_LOCATION="$w/cache/" \
  POWERARM_HOSTSHELL=1 \
  "$pbash" 'printf "%s|%s" "$(uname -m)" "$(/bin/sh -c "uname -m")"')
if [ "$out7" = "aarch64|aarch64" ]; then
  ok "POWERarmBash: stayed inside aarch64 guest even when caller set POWERARM_HOSTSHELL=1 ($out7)"
else
  bad "POWERarmBash escaped unexpectedly: got '$out7', expected 'aarch64|aarch64'"
fi

echo "# check-host-escape: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
