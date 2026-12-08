# Terminal mode

Use the macOS runtime like WSL: from a Windows terminal, with no app windows. Typical use is
building, signing and testing iOS/macOS projects with `xcodebuild`, `xcrun simctl` and
`codesign`.

```powershell
wsm setup --accept-macos-license   # one time: installs macOS (read https://www.apple.com/legal/sla/ first)
wsm shell                          # interactive zsh, starting in this Windows folder
wsm exec xcodebuild -version       # one command; its exit code is wsm's exit code
wsm status
wsm stop
```

## Commands

| Command | What it does |
| --- | --- |
| `wsm setup --accept-macos-license` | Runs the same automated setup as the setup window and prints its progress. If an earlier setup stopped part-way, it continues on the existing disk and installer. Ctrl+C stops following; setup continues in the WSM service. |
| `wsm start` | Starts or resumes the runtime and waits until macOS accepts SSH. |
| `wsm stop` | Shuts macOS down and stops the runtime. |
| `wsm status` | Service and runtime state, SSH port, open SSH sessions, app windows and resources. Exit code 0 only when ready. |
| `wsm shell [--cd <dir> \| --home] [-c <script>]` | Interactive login zsh, or a zsh script with `-c`. |
| `wsm exec [--cd <dir> \| --home] [--] <cmd> [args...]` | Runs one command with its arguments preserved exactly (no shell expansion; use `wsm exec sh -c '...'` for pipes). |
| `wsm ssh-config [alias]` | Prints a `~/.ssh/config` block so plain `ssh wsm`, `scp`, `rsync` and editors' remote-SSH work too. |
| `wsm reims-ctl <args...>` | Runs WSM's copy of `reims-ctl`, the program that defines and runs the VM, on WSM's own VM (`wsm-default`). See [VM settings](#vm-settings). |

Commands start the WSM service and the runtime when needed.

## Start directory

Like WSL's `/mnt/c`, WSM mounts the Windows drives at `~/Windows/<drive>` in macOS, so
`C:\src\app` is `~/Windows/C/src/app`. `wsm shell` and `wsm exec` start in the guest path of
the current Windows folder:

- `wsm shell` falls back to `~` (with a note) when that folder isn't available in macOS.
- `wsm exec` fails instead, so a command never runs in the wrong folder. Pass `--home` or
  `--cd <macOS dir>` to choose explicitly.

Windows drives are shared over WebDAV, which is slower than the macOS disk. For large builds,
keep the project in macOS (for example `~/src`, with `git clone` there) or keep `DerivedData` in
macOS, which is Xcode's default.

## Idle pausing

WSM pauses the runtime a few minutes after the last app window closes. SSH connections into the
runtime that WSM did not open itself (`wsm shell`, `wsm exec`, plain ssh, editors) count as
activity, so a build is not frozen part-way. To turn pausing off entirely, create an empty file
`runtime\config\no-autopause` in the WSM folder.

## VM settings

WSM's VM is managed by `reims-ctl`. Run it through `wsm reims-ctl`: WSM keeps the VM, its
downloads and (on installations since registries were isolated) the list of VMs in its own folder,
and `wsm reims-ctl` sets up the same environment as the WSM service. Run on its own,
`reims-ctl` reports "no VM named wsm-default".

```powershell
wsm reims-ctl show wsm-default
wsm stop
wsm reims-ctl set wsm-default --graphics vmware-svga   # no GPU acceleration
wsm reims-ctl set wsm-default --graphics reims-vgpu    # WSM's GPU device (the default)
```

Most settings need the VM stopped. Don't change the VM while setup is running: setup starts and
stops it itself.

`--graphics vmware-svga` gets macOS working on a host GPU that WSM's graphics don't support yet
(the VM's log shows the device being lost). macOS then has no GPU acceleration, and apps that need
Metal, such as the iOS Simulator, don't run.

## Xcode

Xcode is installed like any app (WSM library or opening its `.xip`/`.app`). WSM then selects it,
accepts its license and installs its first-launch components, so `xcodebuild` works over SSH
without opening Xcode. The iOS Simulator needs the runtime's virtual GPU (Metal), so a
Vulkan-capable host GPU is still required.

Signing for devices or distribution needs your certificates in the login keychain. Over SSH the
keychain is locked, so unlock it first in the same session:

```sh
security unlock-keychain -p "$KEYCHAIN_PASSWORD" ~/Library/Keychains/login.keychain-db
```
