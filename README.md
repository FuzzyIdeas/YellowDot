# clean-menubar

Keep the macOS menu bar clean by removing the recording dot, the sensor pill and the status glow.

Needs System Integrity Protection reduced (see Requirements). Tested on macOS 27.2 and 27.3.

## What it removes

- **Glow**: the highlight behind the recording dot
- **Dot**: the small filled circle at the far right of the menu bar (built-in and external displays)
- **Pill**: the large orange sensor indicator further left in the menu bar
- **AX indicator**: the blue Live Activity pill listing apps with the Accessibility permission (macOS 27.3 and later)

The glow, dot and pill last until reboot. The AX indicator persists across reboots.

## Requirements

The tool reads and patches the memory of WindowServer and ControlCenter, so it needs System Integrity Protection reduced. Two configurations work:

- Full off: `csrutil disable`.
- Narrower: `csrutil enable --without debug --without fs`, which keeps Kext Signing, NVRAM, Kernel Integrity and Authenticated Root on. It is enough for everything the tool removes.

Set either one from recovery, then restart. The `csrutil` tool reports the narrower one as an unsupported configuration, so a future macOS may stop honouring it.

## Install

```
./install.sh
```

The script compiles the tool, installs it to `/usr/local/bin/clean-menubar`, and sets up a LaunchDaemon that re-applies on login and every 5 minutes.

## Usage

```
sudo clean-menubar            # apply
sudo clean-menubar --revert   # restore
sudo clean-menubar --status   # check
```

## Uninstall

```
sudo launchctl bootout system/com.lowtechguys.clean-menubar
sudo rm /usr/local/bin/clean-menubar
sudo rm /Library/LaunchDaemons/com.lowtechguys.clean-menubar.plist
```

## How it works

The tool finds each target function at runtime by scanning for known instruction patterns and string references, so it survives minor changes across macOS point releases.

- **Glow**: finds `CARenderUpdateSetSecureIndicatorsEnabled` through `dlsym` and replaces the CSEL with MOV X9, #0.
- **Dot**: finds `PKGSystemStatusIndicatorsRebuildIfNeeded` in SkyLight by matching its prologue, and replaces the first instruction with RET.
- **Dot (external)**: calls `SLSSetSuppressPrivacyIndicatorOnExternalDisplays`.
- **Pill**: searches ControlCenter's memory for the "Active activity attributions changed" string, decodes the ADRP+ADD pair that references it, walks backward to the function prologue, and replaces it with RET.
- **AX indicator**: disables the `AX_TRANSPARENCY_INDICATOR` feature flag, hides the NSStatusItem through defaults, and restarts AXVisualSupportAgent.
