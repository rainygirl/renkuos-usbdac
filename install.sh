#!/bin/bash
#
# renku-usbdac — build, install, and switch default audio output to a
# USB DAC that is already enumerated by Haiku's usb_audio driver.

set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

step() { printf '\n==> %s\n' "$*"; }
die()  { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

command -v g++  >/dev/null || die "g++ not found"
command -v make >/dev/null || die "make not found"

step "Building userspace tool"
make -C userspace

step "Installing binary + launch_daemon job"
make install

BIN=/boot/home/config/non-packaged/bin/renku-usbdac

step "Listing physical audio outputs"
"$BIN" list || true

step "Trying to set USB DAC as default output"
if "$BIN" set-usb; then
    "$BIN" status
    step "Starting watch daemon for this session"
    # Kill any stale instance from an earlier install, then start a
    # fresh one. launch_daemon will pick it up itself on next login,
    # but starting it now means hot-plug works immediately.
    #
    # Haiku `ps` columns are: command argv..., team-id, thread-count,
    # ... so the team id is the field that follows the "watch" arg.
    for TEAM in $(ps 2>/dev/null \
            | awk '/renku-usbdac watch/ && !/awk/ {
                for (i=1;i<=NF;i++) if ($i=="watch") { print $(i+1); break }
            }'); do
        kill "$TEAM" 2>/dev/null || true
    done
    mkdir -p /boot/home/config/var/log
    nohup "$BIN" watch </dev/null \
        > /boot/home/config/var/log/renku-usbdac-watch.log 2>&1 &
    disown || true

    cat <<EOF

================================================================
Done. The media_server default output is now the USB DAC.
If an application was already playing, it may need to be
reopened before it picks up the new output.

Hot-plug: a watch daemon is now running and will switch the
default output on DAC insert / revert to the internal speaker
on DAC remove. It also auto-starts on next login via:

    ~/config/settings/launch/renku-usbdac

Log: /boot/home/config/var/log/renku-usbdac-watch.log
================================================================
EOF
else
    cat <<EOF

No USB DAC node was found.

  * Plug the DAC in and check 'listusb'.
  * 'ls /dev/audio/hmulti' should list a USB entry (e.g. 'usb').
  * syslog should contain 'usb_audio' lines for the device.

Then re-run: $BIN set-usb
EOF
    exit 1
fi
