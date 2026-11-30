#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Apply Track C user-space promotion & launcher cleanup for POWERarm + sleeve:
#   1. Promotes build-track-b (HostShell + powerarm-host-exec + Data/AppConfig) to ~/.local/opt/powerarm-stable
#   2. Repoints ~/.local/bin/POWERarm* + powerarm-host-{exec,shell} symlinks to powerarm-stable
#   3. Stages verified sleeve build into ~/.local/bin/sleeve and cleans stale/broken app records & launchers
#   4. Wraps google-chrome (~/Development/chrome-arm64), code, and factorio with HostShell/THP/CoreIsolate presets
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SLEEVE_BIN="${SLEEVE_BIN:-$HOME/Development/sleeve/build-verify/sleeve}"
STABLE_PREFIX="$HOME/.local/opt/powerarm-stable"

echo "==> 1. Promoting $REPO_ROOT/build-track-b -> $STABLE_PREFIX"
bash "$REPO_ROOT/Scripts/powerarm/promote-stable.sh" "$REPO_ROOT/build-track-b"

echo "==> 2. Updating ~/.local/bin/POWERarm* and powerarm-host-{exec,shell} symlinks"
mkdir -p "$HOME/.local/bin"
for tool in POWERarmBash POWERarmConfig POWERarmGetConfig POWERarmOfflineCompiler \
            POWERarmRootFSFetcher POWERarmServer POWERarmpidof \
            powerarm-host-exec powerarm-host-shell; do
  if [[ -e "$STABLE_PREFIX/Bin/$tool" || -L "$STABLE_PREFIX/Bin/$tool" ]]; then
    ln -snf "$STABLE_PREFIX/Bin/$tool" "$HOME/.local/bin/$tool"
  fi
done

echo "==> 3. Installing verified sleeve binary to ~/.local/bin/sleeve"
if [[ -x "$SLEEVE_BIN" ]]; then
  install -m755 "$SLEEVE_BIN" "$HOME/.local/bin/sleeve"
  rm -f "$HOME/.local/bin/sleeve.prev"
fi

echo "==> 4. Cleaning stale/broken sleeve records and dead launchers"
APPS_DIR="$HOME/.config/powerarm/sleeve/apps"
mkdir -p "$APPS_DIR"
for stale in 4.4.0 GuestThunks avahi pinentry v4l-utils versions claude ladder w6tmp antigravity-ide; do
  rm -f "$APPS_DIR/${stale}.json"
done

# Remove dead launchers whose target directories no longer exist or are legacy x86 shims
rm -f "$HOME/.local/bin/antigravity-ide" \
      "$HOME/.local/bin/bun-x86" \
      "$HOME/.local/bin/claude-x86" \
      "$HOME/.local/bin/code.pre-sleeve" \
      "$HOME/.local/share/applications/code-arm64.desktop.pre-sleeve" \
      "$HOME/.local/share/applications/google-chrome-powerarm.desktop"

# Replace broken manual ~/.local/bin/google-chrome (/opt/google/chrome/chrome) with sleeve-managed Chrome 154 arm64
rm -f "$HOME/.local/bin/google-chrome"

echo "==> 5. Refreshing sleeve records & wrappers for google-chrome, code, and factorio"
"$HOME/.local/bin/sleeve" add "$HOME/Development/chrome-arm64"
"$HOME/.local/bin/sleeve" add "$HOME/Development/vscode-arm64/current"
"$HOME/.local/bin/sleeve" add "$HOME/Development/factorio-arm64/current"

for app in google-chrome code factorio; do
  "$HOME/.local/bin/sleeve" wrap "$app" --yes
done

echo ""
echo "==> User-space apply complete. Finish with root binfmt + mise fragment refresh:"
echo "    sudo sh $REPO_ROOT/Scripts/powerarm/register-binfmt.sh"
echo "    sudo install -m644 $HOME/Development/omarchy-ppc64le/upstream/omarchy-ppc64le-platform/etc/mise/conf.d/platform-ppc64le.toml /etc/mise/conf.d/platform-ppc64le.toml"
echo "    mise reshim --system"
echo "    bash $REPO_ROOT/Scripts/powerarm/check-binfmt-inode.sh"
