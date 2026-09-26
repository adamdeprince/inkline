# USB implementation

Adapted with the owner's permission from Adam de Prince's Inkline Outpost
`/home/root/usb-modes` on the tablet, snapshot 2026-09-16. The FunctionFS
descriptors and control handler originate there. The original files remain
untouched. The optional Outpost companion supplies userspace PPP, goTenna Mesh and a
persistent terminal proxy.
Build a combined installer with `scripts/package.py --outpost-bundle /path/to/inkline-outpost-rm2.tar.gz`.

`inkline-usb` owns a separate `inkline_keyboard` gadget and service. It shares
Outpost's mode lock so the two switchers cannot change the controller at once.
Explicit mode changes disarm Auto and end an active modem call before assigning the shared USB port; unknown bound gadgets are rejected. Installation
does not switch USB modes or enable Wi-Fi access. Boot still creates the stock
Ethernet gadget. Runtime state and locks are on `/run`; typed text is never
logged. All bundled Python entry points use `-B`.

The Qt UI and command-line sender use the same encoder. `--stream` accepts
bounded JSON lines on stdin (one `text` or `key` member), acknowledges each
completed request on stdout, and never interprets text as shell commands.
Only one sender holds the endpoint lock. EOF, cancellation, errors and exit
attempt a release-all report. The UI terminates this subprocess when hidden,
paused or closed; no keystrokes are automatically replayed after an error.

Files have no fixed size limit. A small read buffer is validated and encoded
incrementally. Seekable input gets a full preflight and rewind before opening
USB; pipes are checked as they arrive, without spooling. The second pass also
validates text, but callers should keep source files unchanged during a send.
Universal newline handling spans buffers; an optional UTF-8 BOM is removed.

User instructions are maintained in `docs/manual/*.tex`, compiled into the
single nine-language `docs/Inkline Manual.pdf` and imported into My files by
the installer when the stock USB web interface is available.

Run `python3 -B tests/usb_keyboard_tests.py -v`,
`python3 -B tests/usb_mode_tests.py -v`, and the `usb_typewriter_ui` CTest.
Use `/tmp` for tablet test files. Physical HID tests must exclusively capture
the matching keyboard on the receiving host before transmitting test text.

All setup pages share the Main / Shortcuts / USB / Wi-Fi / Done footer.
The USB UI offers Network / Send keyboard / Receive keyboard / Modem / goTenna, with
controls appropriate to the selected mode. Modem contains an editable dial
number (default `#777`) and Off / On / Auto. On calls immediately; Auto calls on
proxy demand and hangs up after the last connection closes. A slider selects
0–5 minutes of delay in 15-second steps, saving once when released. Open idle SSH sessions and active Skiff UDP associations
hold the call. Settings/status polling and terminal creation never dial.
Selecting another USB mode releases the modem even between Auto calls. A USB
SSH session cannot switch away from networking. Outpost is optional; without
it Modem and goTenna explain which package to install.

The Outpost proxy supports SOCKS5 TCP and UDP through Wi-Fi, userspace PPP or
goTenna, always at `127.0.0.1:1080`. Selecting goTenna selects the mesh even
while Wi-Fi is available; `.mesh` names resolve in the radio stack. Select the
mode and Connect. The public channel is built in; first connection saves a
unique name and GID automatically, with no key exchange or pairing.
The tablet gets its own GID, uses no TUN or kernel routing, and requires another
peer to advertise Internet gateway service for Internet destinations. Changing
USB mode stops the radio; selecting it or opening settings never connects.

Modem On/Auto can optionally share the proxy over the current Wi-Fi LAN. The
UI displays the complete `export ALL_PROXY=socks5h://IP:1080` command. Sharing
is off by default, permits clients on that subnet, and treats Wi-Fi as the
local network while all terminal/shared proxy traffic uses the modem. Turning
sharing off or losing Wi-Fi closes its clients and releases their Auto leases.

Goblin Skiff uses `--socks5-proxy=127.0.0.1:1080` for both SSH and UDP, including
DNS. The installer preserves SSH host rules while disabling ControlMaster,
ControlPath and ControlPersist device-wide. Its appended bandwidth defaults
keep post-quantum key exchange and host-key verification, reduce algorithm
proposals, enable compression, and suppress optional probes/key proofs. The battery footer and prompt
show modem state without probing the phone. Installation requires Modem Off
with goTenna disconnected, and preserves the current USB role and open terminals.
