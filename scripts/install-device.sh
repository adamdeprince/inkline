#!/bin/sh
# Run from a verified, unpacked Inkline bundle on the tablet.
set -eu
ulimit -c 0
umask 077
payload=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=/home/root/.local/share/inkline
check_only=false
case "${1:-}" in --check) check_only=true ;; '') ;; *) echo 'Usage: install-device.sh [--check]' >&2; exit 2 ;; esac
fail() { printf 'Inkline: %s\n' "$*" >&2; exit 1; }
test "$(id -u)" = 0 || fail 'Install as root on the tablet.'
test "$(uname -m)" = armv7l || fail 'This bundle requires reMarkable 2 (ARMv7).'
test "$(cat /sys/devices/soc0/machine)" = 'reMarkable 2.0' || fail 'This bundle supports reMarkable 2 only.'
firmware=$(sed -n 's/^REMARKABLE_RELEASE_VERSION=//p' /usr/share/remarkable/update.conf | tr -d '"')
case "$firmware" in 3.27.*) ;; *) fail "Firmware $firmware is outside the supported 3.27 line; tested on 3.27.3.0." ;; esac
for mountpoint in /tmp /dev/shm /run; do
    awk -v p="$mountpoint" '$2 == p && $3 == "tmpfs" { ok=1 } END { exit !ok }' /proc/mounts || fail "$mountpoint must be RAM backed."
done
awk '/^SwapTotal:/ { ok=($2 == 0) } END { exit !ok }' /proc/meminfo || fail 'Disable swap before using this RAM-only graphics configuration.'
for required in /usr/lib/plugins/platforms/libepaper.so /usr/lib/plugins/scenegraph/libqsgepaper.so \
    /usr/lib/plugins/platforms/libqoffscreen.so /usr/share/fonts/ttf/noto/NotoMono-Regular.ttf; do
    test -r "$required" || fail "Missing firmware dependency: $required"
done
for command in systemctl systemd-inhibit sha256sum mktemp tar flock awk cmp; do command -v "$command" >/dev/null || fail "Missing command: $command"; done
test -x /bin/bash || fail 'Bash is required to load ~/.bashrc for interactive shells.'
test -w /etc/systemd/system || fail '/etc/systemd/system must be writable to install the keyboard launcher.'
exec 9>/run/inkline-manage.lock
flock -x 9
test ! -L "$root" || fail 'The install directory must not be a symlink.'
if [ -e "$root" ]; then
    test -f "$root/.inkline-managed" && test "$(cat "$root/.inkline-managed")" = inkline-v1 || fail "Refusing to overwrite an unrecognized directory: $root"
fi
if [ -e /home/root/inkline ] || [ -L /home/root/inkline ]; then
    test ! -L /home/root/inkline && test "$(sed -n '2p' /home/root/inkline)" = '# Inkline managed launcher' || fail 'An unrelated /home/root/inkline already exists.'
fi
battery_command=/home/root/.local/bin/inkline-battery
if [ -e "$battery_command" ] || [ -L "$battery_command" ]; then
    test -L "$battery_command" && test "$(readlink "$battery_command")" = "$root/current/inkline-battery" || \
        fail "An unrelated $battery_command already exists."
fi
wifi_command=/home/root/.local/bin/inkline-wifi
if [ -e "$wifi_command" ] || [ -L "$wifi_command" ]; then
    test -L "$wifi_command" && test "$(readlink "$wifi_command")" = "$root/current/inkline-wifi" || \
        fail "An unrelated $wifi_command already exists."
fi
cd "$payload"
sha256sum -c SHA256SUMS >/dev/null || fail 'Bundle checksum verification failed.'
sh "$payload/hotkey-service.sh" check
sh "$payload/usb/install.sh" check
scratch=$(mktemp -d /tmp/inkline-check.XXXXXX)
trap 'rm -rf -- "$scratch"' EXIT
trap 'exit 130' HUP INT TERM
mkdir "$scratch/cache"
env TMPDIR="$scratch" XDG_RUNTIME_DIR="$scratch" XDG_CACHE_HOME="$scratch/cache" \
    QML_DISABLE_DISK_CACHE=1 QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software QSG_RENDER_LOOP=basic \
    "$payload/inkline" --check || fail 'Application compatibility check failed; nothing was installed.'
if [ -d "$payload/outpost" ]; then
    mkdir -p /run/rm-usb
    exec 8>/run/rm-usb/mode.lock
    flock -n -x 8 || fail 'Another USB mode change is in progress; retry installation when it finishes.'
    (cd "$payload/outpost" && sha256sum -c SHA256SUMS >/dev/null) || fail 'Modem bundle checksum verification failed.'
    "$payload/outpost/bin/ppp-userspace" --check || fail 'The modem backend cannot run on this tablet.'
    PATH="/home/root/.local/bin:$PATH" command -v python3 >/dev/null || fail 'Install the Python utility before the modem bundle.'
    "$payload/outpost/bin/ssh" -V || fail 'The bundled SSH client cannot run on this tablet.'
    PATH="/home/root/.local/bin:$PATH" python3 -B "$payload/outpost/lib/ssh_config.py" --check || fail 'SSH config cannot be updated safely.'
    PATH="/home/root/.local/bin:$PATH" python3 -B "$payload/outpost/lib/systemd_units.py" check || fail 'Outpost service files conflict with existing configuration.'
    PATH="/home/root/.local/bin:$PATH" python3 -B "$payload/outpost/lib/modem_control.py" install-check || fail 'Choose Modem Off before installing.'
    "$payload/outpost/libexec/goblin-radio" version || fail 'The goTenna driver cannot run on this tablet.'
    PATH="/home/root/.local/bin:$PATH" python3 -B "$payload/outpost/lib/gotenna_control.py" install-check || fail 'Disconnect goTenna before installing.'
fi
if "$check_only"; then
    printf 'Inkline prerequisites passed on firmware %s. No installation changes made.\n' "$firmware"
    exit 0
fi
required_kb=$(du -sk "$payload" | awk '{print 2 * $1 + 10240}')
available_kb=$(df -Pk /home/root | awk 'END {print $4}')
test "$available_kb" -ge "$required_kb" || fail 'Insufficient space in /home for installation and rollback.'
# Existing processes keep using their immutable release. The new current link
# takes effect on the next launch, preserving open shells during an update.
running=false
if systemctl is-active --quiet inkline.service; then running=true; fi
mkdir -p "$root/releases"
printf 'inkline-v1\n' > "$root/.inkline-managed"
release=$(sha256sum SHA256SUMS | cut -c1-16)
stage=$(mktemp -d "$root/.stage.XXXXXX")
trap 'rm -rf -- "$scratch" "$stage"' EXIT
cp -R "$payload/." "$stage/"
(cd "$stage" && sha256sum -c SHA256SUMS >/dev/null) || fail 'Installed file verification failed.'
if [ -d "$root/releases/$release" ]; then
    (cd "$root/releases/$release" && sha256sum -c "$payload/SHA256SUMS" >/dev/null) || fail 'Existing release has been modified.'
    rm -rf -- "$stage"
else
    mv "$stage" "$root/releases/$release"
fi
ln -s "releases/$release" "$root/.current.$$"
mv -Tf "$root/.current.$$" "$root/current"
mkdir -p /home/root/.local/bin
if [ ! -L "$battery_command" ]; then ln -s "$root/current/inkline-battery" "$battery_command"; fi
if [ ! -L "$wifi_command" ]; then ln -s "$root/current/inkline-wifi" "$wifi_command"; fi
cp "$root/current/inkline-launcher" /home/root/.inkline-launcher.new
chmod 700 /home/root/.inkline-launcher.new
mv -f /home/root/.inkline-launcher.new /home/root/inkline
prompt_file=/home/root/.bashrc
prompt_tmp=$(mktemp /tmp/inkline-bashrc.XXXXXX)
if [ -f "$prompt_file" ]; then
    awk '/^# >>> Inkline battery prompt >>>$/ { managed=1; next }
         /^# <<< Inkline battery prompt <<<$/{ managed=0; next }
         !managed { print }' "$prompt_file" > "$prompt_tmp"
fi
cat >> "$prompt_tmp" <<'INKLINE_PROMPT'
# >>> Inkline battery prompt >>>
# Inkline shells show useful device state instead of the fixed hostname.
if [ "${TERM_PROGRAM:-}" = inkline ]; then
    PS1='$(inkline-battery --prompt 2>/dev/null) \w \$ '
fi
# <<< Inkline battery prompt <<<
INKLINE_PROMPT
if [ ! -f "$prompt_file" ] || ! cmp -s "$prompt_tmp" "$prompt_file"; then cat "$prompt_tmp" > "$prompt_file"; fi
rm -f "$prompt_tmp"
if systemctl is-active --quiet inkline-hotkey.service; then systemctl stop inkline-hotkey.service; fi
sh "$root/current/hotkey-service.sh" install
sh "$root/current/usb/install.sh" install
if [ -d "$root/current/outpost" ]; then
    mkdir -p /home/root/usb-modes
    # Running SSH sessions retain their old executable inode during upgrades.
    for component in "$root/current/outpost/"*; do
        if [ "${component##*/}" = libexec ]; then
            mkdir -p /home/root/usb-modes/libexec
            for runtime in "$component/"*; do
                [ -f "$runtime" ] || fail 'Unexpected runtime directory in the Outpost bundle.'
                runtime_tmp=$(mktemp /home/root/usb-modes/libexec/.runtime.XXXXXX)
                cp "$runtime" "$runtime_tmp"
                if [ -x "$runtime" ]; then chmod 755 "$runtime_tmp"; else chmod 644 "$runtime_tmp"; fi
                mv -f "$runtime_tmp" "/home/root/usb-modes/libexec/${runtime##*/}"
            done
        else
            cp -R "$component" /home/root/usb-modes/
        fi
    done
    /home/root/usb-modes/install-on-tablet.sh --modem-only
fi
systemctl daemon-reload
systemctl start inkline-hotkey.service
systemctl is-active --quiet inkline-hotkey.service || fail 'The keyboard launcher did not start.'
"$root/current/install-manual.sh" || printf 'Manual import skipped; the PDF is included in the installed bundle.\n'
printf 'Inkline installed on firmware %s.\nLaunch on the tablet: Opt+RightAlt+T\nSSH fallback: ~/inkline start\nRemove: ~/inkline uninstall\n' "$firmware"
if "$running"; then printf 'Your current terminals are still running. Quit and reopen Inkline to use this update.\n'; fi
