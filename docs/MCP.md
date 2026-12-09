# MCP server: AI agents in macOS

`wsm mcp` is a [Model Context Protocol](https://modelcontextprotocol.io) server. It lets AI agents
(Claude Code, Claude Desktop, VS Code, Cursor and other MCP clients) work inside WSM's macOS:
- run commands and long background jobs
- manage files, and move them between Windows and macOS
- see the screen and drive the mouse and keyboard
- control apps and windows
- build, sign and test with Xcode, the iOS Simulator and real devices

The server runs on Windows and speaks MCP over stdin/stdout. It starts (or resumes) the macOS
runtime by itself when a tool needs it.

## Connecting a client

Use the full path of `wsm.exe` in WSM's `bin` folder. For an installed WSM that is
`%LOCALAPPDATA%\Programs\WSM\bin\wsm.exe`.

**Claude Code**

```powershell
claude mcp add wsm -- "C:\Users\<you>\AppData\Local\Programs\WSM\bin\wsm.exe" mcp
```

**Claude Desktop, Cursor and other clients** (`mcpServers` in their JSON settings):

```json
{
  "mcpServers": {
    "wsm": {
      "command": "C:\\Users\\<you>\\AppData\\Local\\Programs\\WSM\\bin\\wsm.exe",
      "args": ["mcp"]
    }
  }
}
```

**VS Code** (`.vscode/mcp.json`):

```json
{ "servers": { "wsm": { "type": "stdio", "command": "C:\\...\\WSM\\bin\\wsm.exe", "args": ["mcp"] } } }
```

### Options

| Option | Effect |
| --- | --- |
| `--only=shell,file_read,...` | Offer only these tools |
| `--disable=host_shell,signing` | Offer all tools but these |
| `--no-keep-awake` | Let WSM pause the idle runtime even while the agent works (see below) |

The macOS runtime must be installed first. Install it with `wsm setup --accept-macos-license`, or
have the agent call `runtime` with `action=setup` after you have accepted Apple's macOS licence.
If an earlier setup stopped part-way, either one continues it on the existing disk. Other tools
refuse to start the runtime until setup has finished. VM settings such as the graphics device
are changed with `wsm reims-ctl` (see [Terminal mode](TERMINAL.md#vm-settings)), which an agent
can run through `host_shell`.

## Tools

The server has 30 tools, in these groups. Each tool's own description, as the client lists it,
gives every option.

### Runtime and environment

| Tool | What it does |
| --- | --- |
| `runtime` | `status`, `start`, `stop`, `restart`, `sleep`, `log`, `setup_plan`, `setup` (installs macOS), `setup_progress`, `resources` (CPUs and memory), `keep_awake` |
| `system_info` | macOS and Xcode versions, CPU, memory, disk, simulator runtimes, signing identities, developer tools |
| `packages` | Homebrew: `ensure` (installs Homebrew), `install`, `uninstall`, `upgrade`, `list`, `search`, `info`, `run`. Current Homebrew won't install on an Intel (x86_64) Mac; there, use release binaries (`file_ops` `download`), `pip3 install --user` or `npm` |
| `daemon_api` | Direct access to the WSM service's HTTP API: anything the WSM window can do |

### Commands

| Tool | What it does |
| --- | --- |
| `shell` | Runs a command in macOS and returns its exit code, stdout and stderr |
| `job` | Background commands that keep running between calls: `start`, `status`, `output`, `wait`, `stop`, `list`, `remove` |
| `host_shell` | Runs a command on the Windows PC (PowerShell, pwsh or cmd) |
| `processes` | `list`, `kill`, `ports` (listening TCP ports), `tree` |
| `wait_for` | Waits for a file, text in a file, a process, a port, an HTTP answer, a command or a window |
| `logs` | Unified log `show` and `stream`, crash reports (`crashes`, `crash`) |
| `port_forward` | Forwards TCP ports between Windows and macOS: a macOS server reachable from Windows, or the reverse |

**`shell` details**
- Runs as the user `wsm` in a login zsh, so Homebrew and the Xcode tools are on `PATH`.
- `sudo` needs no password.
- Commands are stopped at their timeout (600 s by default), along with anything they started in macOS.
- Output past the limit keeps its head and tail.

**`job` details**
- Output goes to a log in macOS and can be read incrementally by byte offset.
- `wait` can stop as soon as the output matches a regular expression, such as `Server started`.
- Jobs survive client disconnects.
- Results always include `running`, plus `exit_code` (null while the job runs); `wait` adds
  `reason` (`exited`, `matched`, `timeout`, `lost`).
- Lines redrawn with a carriage return (progress bars, download counters) come back as their last state only;
  `strip_cr=false` returns the raw bytes. `tail_lines` keeps only the last N lines.
- People can watch them: **Agent jobs** in the WSM window and the **Jobs** tab of
  [wsm remote](REMOTE.md) list every job (running, finished, lost) with its command, directory,
  times and exit code, and stream its output as it is written. From there a job can also be
  stopped or removed. The jobs stay in macOS (`~/.wsm-mcp/jobs/<id>/`) until `remove`.

### Files

| Tool | What it does |
| --- | --- |
| `file_read` | Text, with line ranges and optional line numbers; images come back as images; other binary data as base64 |
| `file_write` | Creates, overwrites or appends, from text or base64 |
| `file_edit` | Exact-text replacement; nothing is written unless every edit matches |
| `file_list` | Lists a folder, optionally recursive, with name, type and size filters |
| `file_search` | grep through files, skipping build and dependency folders |
| `file_ops` | `stat`, `exists`, `mkdir`, `delete`, `move`, `copy`, `chmod`, `symlink`, `touch`, `realpath`, `size`, `hash`, `unquarantine`, `extract`, `compress`, `download` (a URL into macOS, checked against `sha256`) |
| `transfer` | Copies files or folders between Windows and macOS over SSH |
| `path` | Translates `C:\x` to and from `~/Windows/C/x` |

macOS reaches Windows drives at `~/Windows/<drive letter>/` over WebDAV, so tools also accept
Windows paths such as `C:\proj`. Builds are much faster on the macOS disk: `transfer` a project
in first. Folders go as tar, which keeps permissions and symlinks, and `transfer` can skip
patterns such as `.git` or `node_modules`.

An agent on another machine, which can't use `transfer`, can upload through
[wsm remote](REMOTE.md) with its access token. The upload is written atomically, and the reply
gives the path, size and SHA-256. With `sha256=` set, a mismatched upload is deleted:

```sh
curl -T app.zip -H "Authorization: Bearer $TOKEN" \
  "https://10.0.1.2:17430/api/files?path=~/uploads/app.zip&sha256=<hex>"
# {"ok":true,"path":"/Users/wsm/uploads/app.zip","size":1234,"sha256":"..."}
```

Add `--cacert` with the remote's CA certificate, or `-k`. `mode=755` sets permissions.

### Screen, input and apps

| Tool | What it does |
| --- | --- |
| `screenshot` | The screen, a window, an app's front window, a region, or a simulator's screen. Scaled down for the agent; can also be saved at full size |
| `mouse` | `click`, `double_click`, `triple_click`, `right_click`, `middle_click`, `move`, `down`, `up`, `drag`, `scroll`, with modifier keys held |
| `keyboard` | Types text, or pastes it through the clipboard for non-US characters; presses combinations like `cmd+s` |
| `ui` | Accessibility tree: `tree`, `find`, `get`, `press`, `perform`, `set_value`, `focus`, `click`, `menu` (such as `File > Export...`), `activate` |
| `window` | `list` (with bounds in screen pixels), `activate`, `hide`, `unhide`, `move`, `resize`, `minimize`, `close`, `raise` |
| `app` | `running`, `installed`, `library`, `launch`/`open` (by bundle id, name, path, document or URL), `quit`, `activate`, `hide`, `install` (`.dmg`, `.pkg`, `.zip`, `.app`, `.xip`), `info` |
| `clipboard` | Gets or sets the macOS clipboard |

- `screenshot`, `mouse` and `keyboard` act on the virtual machine's display and input devices from
  Windows. They need no macOS permissions and work everywhere, including the login window and
  Setup Assistant. After a screenshot, mouse coordinates are pixels of that image by default.
- `ui` uses macOS accessibility, which macOS must allow for SSH sessions. If it isn't allowed, the
  error explains how to grant it: in System Settings, Privacy & Security, Accessibility, enable
  `/usr/libexec/sshd-keygen-wrapper`. The agent can do that itself with `screenshot` and `mouse`.
- Apps the agent opens show their windows on the Windows desktop, as any WSM app does.

### Building, signing and testing

| Tool | What it does |
| --- | --- |
| `xcode` | `build`, `test`, `build_for_testing`, `test_without_building`, `clean`, `analyze`, `archive`, `export_archive`, `list`, `settings`, `destinations`, `resolve_packages`, `sdks`, `version`, `setup`, `custom` |
| `simulator` | Everything `simctl` does: list, create, boot, install, launch (with console capture), terminate, URLs, screenshots and video, location, push notifications, privacy, appearance, status bar, logs, app containers, media, certificates, pasteboard, raw `simctl`. Also in-app UI: `tap`, `long_press`, `swipe`, `type`, `key`, `button`, `ui_tree`, `tap_element`, `wait_for`, `screen_info` |
| `device` | Physical devices: passes a USB iPhone or iPad from Windows into macOS (`usb_list`, `usb_attach`, `usb_detach`), then `devicectl` (`list`, `info`, `apps`, `install`, `uninstall`, `launch`) |
| `signing` | `identities`, `import_p12`, `import_certificate`, `install_wwdr` (Apple intermediate certificates), `install_profile`, `list_profiles`, `remove_profile`, `codesign`, `verify`, `entitlements`, `notarize` |

**`xcode` details**
- Returns a summary instead of the whole log: the result, errors, warnings, failing tests, the
  `.xcresult` summary for tests, the last lines, and the path of the full log in macOS.
- `code_signing=none` builds for the Simulator without certificates.
- `background=true` runs the build as a job.
- `setup` selects an installed Xcode, accepts its licence, runs its first-launch tasks and can
  download platforms such as iOS.

**`simulator` UI details**
- Taps, swipes and typing go straight to the simulated device. They need no Simulator window
  and no focus, so nothing on the macOS desktop can get in the way.
- Coordinates are device points. `screenshot` with `target=simulator` returns an image the size
  of the screen in points (for example 402x874 for an iPhone 17), so x and y read off it can be
  passed as they are. `units=pixels` takes native pixels.
- `ui_tree` lists the app's accessibility elements with type, label, value, identifier and frame.
  `tap_element` and `wait_for` find elements by `label` (case-insensitive substring, or `exact`),
  `id` or `type`. A Flutter app exposes its `Semantics` labels this way.
- `type` with `label`, `id` or `type` (such as `type=TextField`, `index=1`) taps that field first.
  `clear=true` empties the field first, and `submit=true` presses return afterwards. Text goes in
  as key presses on the simulator's keyboard layout. Characters the layout lacks, such as
  Vietnamese on a US layout, go through the device pasteboard, and the tool answers iOS's "Allow
  Paste" prompt itself.
- `alert` shows the iOS alert or sheet covering the app, with its text and buttons. `value=accept`
  or `value=dismiss` taps the likely button (Allow, OK, Don't Allow, Cancel...), and `label` taps a
  named one. `ui_tree`, and the errors from `tap_element` and `wait_for`, warn when an alert is
  covering the app.
- `logs` with `bundle_id` filters on the app's subsystem and its real process name. That name is
  read from the installed app: a Flutter app's process is `Runner`.
- `screenshot_after=true` returns a screenshot with the result, which saves a round trip.
- These actions use [AXe](https://github.com/cameroncooke/AXe) (GPL-3.0). WSM downloads it to
  `~/.wsm-mcp/tools/axe` the first time it is needed, rather than shipping it.

**`signing` details**
- `codesign` over SSH can't show macOS's keychain prompt. The tool therefore unlocks the login
  keychain with the password WSM keeps for the macOS account, and sets the key access list when
  it imports a `.p12`.

## A typical session

1. Check what is installed: `runtime` (`status`), then `system_info`.
2. Prepare the machine:
   - Install Xcode: `app` (`install`, `path=D:\Downloads\Xcode_16.xip`), then `xcode` (`setup`, `platforms=["iOS"]`).
   - Install other tools: `packages` (`ensure`), then `install` with `names=["xcbeautify","cocoapods"]`.
   - Set up signing: `signing` (`import_p12`, `install_profile`).
3. Bring in the project: `transfer` (`upload`, `windows_path=C:\src\MyApp`, `guest_path=~/src/MyApp`, `exclude=[".git"]`).
4. Build and test:
   - `xcode` (`test`, `workspace=~/src/MyApp/MyApp.xcworkspace`, `scheme=MyApp`, `simulator=iPhone 16`).
5. Run and look:
   - `simulator` (`boot`, `device=iPhone 16`), then `install` and `launch`.
   - `screenshot` (`target=simulator`), then `simulator` (`tap_element`, `label=Sign in`) or
     (`tap`, `x`, `y`) and `wait_for` (`label=Welcome`).
6. Ship:
   - `xcode` (`archive`), then `export_archive`.
   - `transfer` (`download`) of the `.ipa` to Windows.

## Behaviour and limits

- **Keep-awake:** WSM pauses an idle runtime, one with no app windows and no SSH session, after a
  few minutes. While the agent uses tools, for 10 minutes afterwards, and while jobs it started
  are running, the server keeps an idle SSH session open, so builds and tests aren't paused
  mid-way. Change this with `runtime` (`keep_awake`, `mode=on|off|auto`) or `--no-keep-awake`.
- **Cleanup:** everything the server starts on Windows ends when it exits: port forwards, the
  keep-awake session, running commands. Jobs keep running in macOS.
- **Concurrency:** tool calls run concurrently. Clients can cancel a call, and long calls report
  progress (the latest output line) when the client asks for progress.
- **Security:** the server can do anything the WSM user can do, in macOS with root through
  `sudo`, and on Windows with `host_shell`. Only connect agents you trust, and use `--only` or
  `--disable` to narrow what they get.
- **Keychain in shells:** SSH sessions don't unlock the login keychain, so tools that keep secrets
  there fail in `shell` and `job` (for example `gh auth login` reports a locked keychain). Use
  their file-based storage instead, such as `gh auth login --insecure-storage`, or run
  `security unlock-keychain` first. The `signing` and `xcode` tools unlock it themselves.
- **Keyboard layout:** typing as keys assumes a US layout in macOS. Other characters are pasted.
