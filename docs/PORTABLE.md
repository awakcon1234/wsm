# Portable mode

A portable WSM keeps everything in its own folder (the program, the macOS disk, installed apps,
settings and keys) and writes nothing to the PC. Copy or move the folder, to another drive or
another PC, and it keeps working.

## Making a portable WSM

- **From a release package:** `packaging/build-release.ps1 -Portable` builds
  `WSM-<version>-win64-portable.zip`. Extract it anywhere and run `bin\WsmManager.exe`, or use the
  terminal: `bin\wsm.exe setup --accept-macos-license` (see [TERMINAL.md](TERMINAL.md)).
- **From an existing WSM folder:** quit WSM from the tray, then create an empty file named
  `wsm-portable` in the WSM folder (next to `bin`). Its presence is what counts; the content
  doesn't matter. Delete the file to turn portable mode off.

## What changes

| | Installed | Portable |
| --- | --- | --- |
| WSM folder | `%WSM_ROOT%`, `%LOCALAPPDATA%\WSM\root.txt` or the install folder | Always the folder with `wsm-portable`; nothing redirects it |
| App shortcuts | Start menu and Desktop | None. Open apps from the WSM window, or `bin\wsmlaunch.exe <bundle-id>` |
| `.dmg`, `.pkg`, `.app` double-click | Registered for the user (HKCU) | Not registered |
| Start with Windows | Optional (HKCU Run entry) | Unavailable |
| Self-update | Downloads and runs the installer | Unavailable. Extract the new portable package over the folder while WSM is closed |
| macOS disk elsewhere | Optional (another drive) | Refused: move the whole folder instead |
| Diagnostic reports | Desktop | `logs\` in the folder |
| Runtime SSH key | Locked to the account in place | Per-account locked copy in `cache\ssh\` (see below) |

## Moving between PCs and accounts

The macOS disk, OpenCore and firmware are stored relative to the VM's folder, and the GPU driver
is detected again at each start, so the runtime starts on another PC as it is.

Each PC still needs what WSM needs from Windows itself, since none of it can be carried in a
folder: Windows Hypervisor Platform turned on, a Vulkan-capable GPU driver, the WebView2 runtime
(for the WSM window) and the OpenSSH client.

**SSH key.** OpenSSH refuses a private key that other accounts can read, and an account's
identity (SID) differs on every PC. A portable folder therefore keeps its key with the folder's
own permissions, and each Windows account uses a copy only it can read, under
`cache\ssh\<account>\`. A key an installed WSM locked to its account is given the folder's
permissions again on first use, if this account owns it. If it doesn't (the folder came from
another PC with its key still locked), replace the key:

```powershell
bin\wsm.exe repair-access
```

This makes a new key and installs it in macOS through WSM's first-boot repair, a Recovery boot
of a few minutes. macOS, its apps and files are kept.

Anyone who can read the folder can read its SSH key, as they can read the macOS disk itself.
Keep a portable WSM on a drive only you use, or protect the folder (BitLocker To Go, for example).

## Drives

- **Use NTFS.** On FAT32/exFAT, Windows can't restrict who reads the key, so WSM keeps the
  per-account copy in `%LOCALAPPDATA%\WSM\ssh\` instead: the one thing left outside the folder.
  FAT32 also can't hold the macOS disk, which is larger than 4 GB.
- **Use an SSD.** The macOS disk takes 20 GB or more and is read and written constantly. On a USB
  stick or hard disk, macOS and its apps are very slow. An external SSD over USB 3 works.

## What still touches the PC

These are temporary, or written by Windows itself rather than by WSM:

- One screen-capture file in `%TEMP%` (`wsm_stream_frame.ppm`), rewritten while app windows are
  streamed and kept off the runtime's drive for speed.
- Windows' own records of programs that ran: taskbar and notification-area icons, the firewall
  prompt if one appears, the Prefetch cache.
